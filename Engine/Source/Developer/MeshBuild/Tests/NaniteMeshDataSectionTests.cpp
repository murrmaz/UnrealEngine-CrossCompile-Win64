// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#if WITH_LOW_LEVEL_TESTS

#include "Nanite/NaniteMeshDataSection.h"
#include "StaticMeshSection.h"

#include "TestHarness.h"

namespace UE::MeshBuild::Tests
{

// The skinning data type is defined in Engine, which this executable does not link. A section without skinning data, as
// built from a static mesh section, must still copy and move with only its declaration.
TEST_CASE("MeshBuild::NaniteMeshDataSection::Copy and move", "[MeshBuild][Nanite]")
{
	using Nanite::EMeshDataSectionFlags;
	using Nanite::FMeshDataSection;
	using Nanite::FMeshDataSectionArray;

	FMeshDataSectionArray Sections;
	for (int32 Index = 0; Index < 2; ++Index) // More than the one inline section, so the array allocates
	{
		FMeshDataSection& Section = Sections.AddDefaulted_GetRef();
		Section.MaterialIndex = Index + 1;
		Section.FirstIndex = 10 * (Index + 1);
		Section.NumTriangles = 20 * (Index + 1);
		Section.MinVertexIndex = 30 * (Index + 1);
		Section.MaxVertexIndex = 40 * (Index + 1);
		Section.Flags = EMeshDataSectionFlags::CastShadow;
#if WITH_EDITORONLY_DATA
		for (int32 Channel = 0; Channel < MAX_MESH_DATA_TEXCOORDS; ++Channel)
		{
			Section.UVDensities[Channel] = float(Channel + 1);
			Section.Weights[Channel] = float(Index + 1);
		}
#endif
	}

	auto CheckSections = [](const FMeshDataSectionArray& Actual)
	{
		REQUIRE(Actual.Num() == 2);
		for (int32 Index = 0; Index < 2; ++Index)
		{
			const FMeshDataSection& Section = Actual[Index];
			CHECK(Section.MaterialIndex == Index + 1);
			CHECK(Section.FirstIndex == uint32(10 * (Index + 1)));
			CHECK(Section.NumTriangles == uint32(20 * (Index + 1)));
			CHECK(Section.MinVertexIndex == uint32(30 * (Index + 1)));
			CHECK(Section.MaxVertexIndex == uint32(40 * (Index + 1)));
			CHECK(Section.Flags == EMeshDataSectionFlags::CastShadow);
#if WITH_EDITOR
			CHECK(!Section.Skinning.IsValid());
#endif
#if WITH_EDITORONLY_DATA
			for (int32 Channel = 0; Channel < MAX_MESH_DATA_TEXCOORDS; ++Channel)
			{
				CHECK(Section.UVDensities[Channel] == float(Channel + 1));
				CHECK(Section.Weights[Channel] == float(Index + 1));
			}
#endif
		}
	};

	SECTION("A copy has the same sections and leaves the original as it was")
	{
		const FMeshDataSectionArray Copy = Sections;
		CheckSections(Copy);
		CheckSections(Sections);
	}

	SECTION("A move keeps the sections")
	{
		const FMeshDataSectionArray Moved = MoveTemp(Sections);
		CheckSections(Moved);
	}
}

#if WITH_EDITORONLY_DATA

// The Nanite displaced mesh stores its sections as static mesh sections and converts them back when it loads, so a round
// trip must keep every field. Each section sets every flag but one, so a swapped or dropped flag shows.
TEST_CASE("MeshBuild::NaniteMeshDataSection::Static mesh sections round trip", "[MeshBuild][Nanite]")
{
	using Nanite::EMeshDataSectionFlags;
	using Nanite::FMeshDataSection;
	using Nanite::FMeshDataSectionArray;

	constexpr int32 NumSections = 5;
	FStaticMeshSectionArray StaticSections;
	for (int32 Index = 0; Index < NumSections; ++Index)
	{
		FStaticMeshSection& Section = StaticSections.AddDefaulted_GetRef();
		Section.MaterialIndex = Index + 1;
		Section.FirstIndex = 10 * (Index + 1);
		Section.NumTriangles = 20 * (Index + 1);
		Section.MinVertexIndex = 30 * (Index + 1);
		Section.MaxVertexIndex = 40 * (Index + 1);
		Section.bEnableCollision = Index != 0;
		Section.bCastShadow = Index != 1;
		Section.bVisibleInRayTracing = Index != 2;
		Section.bAffectDistanceFieldLighting = Index != 3;
		Section.bForceOpaque = Index != 4;
		for (int32 Channel = 0; Channel < MAX_STATIC_TEXCOORDS; ++Channel)
		{
			Section.UVDensities[Channel] = float(100 * Index + Channel + 1);
			Section.Weights[Channel] = float(200 * Index + Channel + 1);
		}
	}

	const FMeshDataSectionArray MeshDataSections = Nanite::BuildMeshSections(StaticSections);
	REQUIRE(MeshDataSections.Num() == NumSections);
	for (int32 Index = 0; Index < NumSections; ++Index)
	{
		const FStaticMeshSection& In = StaticSections[Index];
		const FMeshDataSection& Section = MeshDataSections[Index];
		CHECK(Section.MaterialIndex == In.MaterialIndex);
		CHECK(Section.FirstIndex == In.FirstIndex);
		CHECK(Section.NumTriangles == In.NumTriangles);
		CHECK(Section.MinVertexIndex == In.MinVertexIndex);
		CHECK(Section.MaxVertexIndex == In.MaxVertexIndex);
		CHECK(EnumHasAnyFlags(Section.Flags, EMeshDataSectionFlags::EnableCollision) == In.bEnableCollision);
		CHECK(EnumHasAnyFlags(Section.Flags, EMeshDataSectionFlags::CastShadow) == In.bCastShadow);
		CHECK(EnumHasAnyFlags(Section.Flags, EMeshDataSectionFlags::VisibleInRayTracing) == In.bVisibleInRayTracing);
		CHECK(EnumHasAnyFlags(Section.Flags, EMeshDataSectionFlags::AffectDistanceFieldLighting) == In.bAffectDistanceFieldLighting);
		CHECK(EnumHasAnyFlags(Section.Flags, EMeshDataSectionFlags::ForceOpaque) == In.bForceOpaque);
		CHECK(!EnumHasAnyFlags(Section.Flags, EMeshDataSectionFlags::Selected | EMeshDataSectionFlags::RecomputeTangents | EMeshDataSectionFlags::Use16BitBoneIndices | EMeshDataSectionFlags::Disabled));
#if WITH_EDITOR
		CHECK(!Section.Skinning.IsValid());
#endif
		for (int32 Channel = 0; Channel < MAX_STATIC_TEXCOORDS; ++Channel)
		{
			CHECK(Section.UVDensities[Channel] == In.UVDensities[Channel]);
			CHECK(Section.Weights[Channel] == In.Weights[Channel]);
		}
	}

	const FStaticMeshSectionArray BackToStatic = Nanite::BuildStaticMeshSections(MeshDataSections);
	REQUIRE(BackToStatic.Num() == NumSections);
	for (int32 Index = 0; Index < NumSections; ++Index)
	{
		const FStaticMeshSection& In = StaticSections[Index];
		const FStaticMeshSection& Out = BackToStatic[Index];
		CHECK(Out.MaterialIndex == In.MaterialIndex);
		CHECK(Out.FirstIndex == In.FirstIndex);
		CHECK(Out.NumTriangles == In.NumTriangles);
		CHECK(Out.MinVertexIndex == In.MinVertexIndex);
		CHECK(Out.MaxVertexIndex == In.MaxVertexIndex);
		CHECK(Out.bEnableCollision == In.bEnableCollision);
		CHECK(Out.bCastShadow == In.bCastShadow);
		CHECK(Out.bVisibleInRayTracing == In.bVisibleInRayTracing);
		CHECK(Out.bAffectDistanceFieldLighting == In.bAffectDistanceFieldLighting);
		CHECK(Out.bForceOpaque == In.bForceOpaque);
		for (int32 Channel = 0; Channel < MAX_STATIC_TEXCOORDS; ++Channel)
		{
			CHECK(Out.UVDensities[Channel] == In.UVDensities[Channel]);
			CHECK(Out.Weights[Channel] == In.Weights[Channel]);
		}
	}
}

#endif // WITH_EDITORONLY_DATA

} // namespace UE::MeshBuild::Tests

#endif // WITH_LOW_LEVEL_TESTS
