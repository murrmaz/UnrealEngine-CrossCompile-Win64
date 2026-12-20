// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

// A static mesh LOD's serialized bytes without Engine: a LOD built from fixed data writes the bytes the editor test
// Editor.Meshes.StaticMesh.SerializedLODBytes pins, and loading them and saving again gives the same bytes.

#if WITH_LOW_LEVEL_TESTS

#include "StaticMeshLODResources.h"
#include "Misc/Crc.h"
#include "Serialization/MemoryReader.h"
#include "Serialization/MemoryWriter.h"
#include "TestHarness.h"
#include "UObject/Package.h"

namespace UE::RenderAssets::Tests
{

namespace StaticMeshLODResourcesTest
{

/** One section of two triangles over four vertices, with one UV channel, vertex colors and samplers. */
void BuildLOD(FStaticMeshLODResources& LOD)
{
	const TArray<FVector3f> Positions = { { 0.0f, 0.0f, 0.0f }, { 100.0f, 0.0f, 0.0f }, { 100.0f, 50.0f, 0.0f }, { 0.0f, 50.0f, 10.0f } };
	const FVector2f UVs[4] = { { 0.0f, 0.0f }, { 1.0f, 0.0f }, { 1.0f, 0.5f }, { 0.0f, 0.5f } };

	LOD.VertexBuffers.PositionVertexBuffer.Init(Positions, /*bInNeedsCPUAccess=*/ true);
	LOD.VertexBuffers.StaticMeshVertexBuffer.Init(Positions.Num(), /*InNumTexCoords=*/ 1, /*bNeedsCPUAccess=*/ true);
	TArray<FColor> Colors;
	for (int32 VertexIndex = 0; VertexIndex < Positions.Num(); ++VertexIndex)
	{
		LOD.VertexBuffers.StaticMeshVertexBuffer.SetVertexTangents(VertexIndex, FVector3f(1.0f, 0.0f, 0.0f), FVector3f(0.0f, 1.0f, 0.0f), FVector3f(0.0f, 0.0f, 1.0f));
		LOD.VertexBuffers.StaticMeshVertexBuffer.SetVertexUV(VertexIndex, 0, UVs[VertexIndex]);
		Colors.Add(FColor(uint8(10 * VertexIndex), uint8(20 * VertexIndex), uint8(30 * VertexIndex), 255));
	}
	LOD.VertexBuffers.ColorVertexBuffer.InitFromColorArray(Colors);
	LOD.IndexBuffer.SetIndices({ 0, 1, 2, 0, 2, 3 }, EIndexBufferStride::Force16Bit);

	FStaticMeshSection& Section = LOD.Sections.AddDefaulted_GetRef();
	Section.MaterialIndex = 0;
	Section.FirstIndex = 0;
	Section.NumTriangles = 2;
	Section.MinVertexIndex = 0;
	Section.MaxVertexIndex = 3;

	LOD.SourceMeshBounds = FBoxSphereBounds(FBox(FVector(0.0, 0.0, 0.0), FVector(100.0, 50.0, 10.0)));
	LOD.MaxDeviation = 0.25f;

	LOD.AreaWeightedSectionSamplers.SetNum(LOD.Sections.Num());
	for (int32 SectionIndex = 0; SectionIndex < LOD.Sections.Num(); ++SectionIndex)
	{
		LOD.AreaWeightedSectionSamplers[SectionIndex].Init(&LOD, SectionIndex);
	}
	LOD.AreaWeightedSampler.Init(&LOD);
}

/** Writes or reads the LOD inline, as the owning mesh does when its buffers are not streamed. */
void Serialize(FArchive& Ar, FStaticMeshLODResources& LOD, uint8 ClassDataStripFlags, bool bFilterEditorOnly)
{
	FStaticMeshLODSerializeParams Params;
	Params.OwnerName = TEXT("StaticMeshLODResourcesSerializeTest");
	Params.ClassDataStripFlags = ClassDataStripFlags;
	Params.bAllowCPUAccess = true;
	Params.bInlined = true;
	Ar.SetFilterEditorOnly(bFilterEditorOnly);
#if WITH_EDITORONLY_DATA
	FStaticMeshLODEditorData EditorData;
	EditorData.WedgeMap = { 0, 1, 2, 0, 2, 3 };
	Params.EditorData = &EditorData;
#endif
	LOD.Serialize(Ar, GetTransientPackage(), /*Idx=*/ 0, Params);
}

/** Saves a LOD built from the fixed data, checks the bytes, then checks that loading and saving again gives the same bytes. */
void CheckFormat(uint8 ClassDataStripFlags, bool bFilterEditorOnly, int32 ExpectedNum, uint32 ExpectedCrc)
{
	TRefCountPtr<FStaticMeshLODResources> LOD = new FStaticMeshLODResources(/*bAddRef=*/ false);
	BuildLOD(*LOD);

	TArray<uint8> Bytes;
	{
		FMemoryWriter Writer(Bytes, /*bIsPersistent=*/ true);
		Serialize(Writer, *LOD, ClassDataStripFlags, bFilterEditorOnly);
	}
	CHECK(Bytes.Num() == ExpectedNum);
	CHECK(FCrc::MemCrc32(Bytes.GetData(), Bytes.Num()) == ExpectedCrc);

	TRefCountPtr<FStaticMeshLODResources> Loaded = new FStaticMeshLODResources(/*bAddRef=*/ false);
	{
		FMemoryReader Reader(Bytes, /*bIsPersistent=*/ true);
		Serialize(Reader, *Loaded, ClassDataStripFlags, bFilterEditorOnly);
		REQUIRE(!Reader.IsError());
		REQUIRE(Reader.AtEnd());
	}
	CHECK(Loaded->GetNumTriangles() == 2);
	CHECK(Loaded->GetNumVertices() == 4);
	CHECK(Loaded->GetNumTexCoords() == 1);
	CHECK(Loaded->bHasColorVertexData);
	CHECK(Loaded->bBuffersInlined);
	CHECK(Loaded->BuffersSize == LOD->BuffersSize);

	TArray<uint8> ResavedBytes;
	{
		FMemoryWriter Writer(ResavedBytes, /*bIsPersistent=*/ true);
		Serialize(Writer, *Loaded, ClassDataStripFlags, bFilterEditorOnly);
	}
	CHECK(ResavedBytes == Bytes);
}

} // namespace StaticMeshLODResourcesTest

TEST_CASE("RenderAssets::StaticMeshLODResources::An inline LOD without editor-only data serializes unchanged", "[RenderAssets][StaticMeshLODResources]")
{
	using namespace StaticMeshLODResourcesTest;
	CheckFormat(FStaticMeshLODResources::GenerateClassStripFlags(/*bStripMinLodData=*/ false, /*bStripRayTracingResources=*/ true), /*bFilterEditorOnly=*/ true, 484, 0xff0950cfu);
}

#if WITH_EDITORONLY_DATA
TEST_CASE("RenderAssets::StaticMeshLODResources::An inline LOD in the editor's format serializes unchanged", "[RenderAssets][StaticMeshLODResources]")
{
	using namespace StaticMeshLODResourcesTest;
	CheckFormat(/*ClassDataStripFlags=*/ 0, /*bFilterEditorOnly=*/ false, 576, 0x6b66e7e4u);
}
#endif

TEST_CASE("RenderAssets::StaticMeshLODResources::Sections serialize with or without their editor-only fields", "[RenderAssets][StaticMeshLODResources]")
{
	FStaticMeshSectionArray Sections;
	for (int32 SectionIndex = 0; SectionIndex < 2; ++SectionIndex)
	{
		FStaticMeshSection& Section = Sections.AddDefaulted_GetRef();
		Section.MaterialIndex = SectionIndex;
		Section.FirstIndex = 3 * SectionIndex;
		Section.NumTriangles = 1;
		Section.MaxVertexIndex = 2;
	}

	SECTION("Without editor-only fields the bytes are those of a filtered archive")
	{
		TArray<uint8> Expected;
		{
			FMemoryWriter Writer(Expected, /*bIsPersistent=*/ true);
			Writer.SetFilterEditorOnly(true);
			Writer << Sections;
		}
		TArray<uint8> Bytes;
		{
			FMemoryWriter Writer(Bytes, /*bIsPersistent=*/ true);
			SerializeStaticMeshSections(Writer, Sections, /*bEditorOnlyFields=*/ false);
		}
		CHECK(Bytes == Expected);

		// An automatic optional package of a cook is loaded unfiltered but holds no editor-only fields
		FStaticMeshSectionArray Loaded;
		FMemoryReader Reader(Bytes, /*bIsPersistent=*/ true);
		Reader.SetFilterEditorOnly(false);
		SerializeStaticMeshSections(Reader, Loaded, /*bEditorOnlyFields=*/ false);
		REQUIRE(!Reader.IsError());
		CHECK(Reader.AtEnd());
		REQUIRE(Loaded.Num() == 2);
		CHECK(Loaded[1].MaterialIndex == 1);
		CHECK(Loaded[1].FirstIndex == 3);
	}

#if WITH_EDITORONLY_DATA
	SECTION("With editor-only fields the bytes are those of an unfiltered archive")
	{
		TArray<uint8> Expected;
		{
			FMemoryWriter Writer(Expected, /*bIsPersistent=*/ true);
			Writer << Sections;
		}
		TArray<uint8> Bytes;
		{
			FMemoryWriter Writer(Bytes, /*bIsPersistent=*/ true);
			SerializeStaticMeshSections(Writer, Sections, /*bEditorOnlyFields=*/ true);
		}
		CHECK(Bytes == Expected);

		FStaticMeshSectionArray Loaded;
		FMemoryReader Reader(Bytes, /*bIsPersistent=*/ true);
		SerializeStaticMeshSections(Reader, Loaded, /*bEditorOnlyFields=*/ true);
		REQUIRE(!Reader.IsError());
		CHECK(Reader.AtEnd());
		CHECK(Loaded.Num() == 2);
	}
#endif
}

} // namespace UE::RenderAssets::Tests

#endif // WITH_LOW_LEVEL_TESTS
