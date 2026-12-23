// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#if WITH_LOW_LEVEL_TESTS

#include "Nanite/NaniteMeshDataSection.h"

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

} // namespace UE::MeshBuild::Tests

#endif // WITH_LOW_LEVEL_TESTS
