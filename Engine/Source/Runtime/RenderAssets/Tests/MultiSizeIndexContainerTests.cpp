// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#if WITH_LOW_LEVEL_TESTS

#include "Rendering/MultiSizeIndexContainer.h"
#include "Serialization/MemoryReader.h"
#include "Serialization/MemoryWriter.h"
#include "TestHarness.h"

namespace UE::RenderAssets::Tests
{

TEST_CASE("RenderAssets::SkeletalMeshIndices::Indices serialize to the cooked layout", "[RenderAssets][SkeletalMeshIndices]")
{
	struct FCase
	{
		uint8 DataTypeSize;
		TArray<uint32> Indices;
		TArray<uint8> Bytes;
	};
	const FCase Cases[] = {
		{ sizeof(uint16), { 0, 2, 0xfffe }, {
			2,
			2, 0, 0, 0, 3, 0, 0, 0,	// element size and count
			0, 0, 2, 0, 0xfe, 0xff } },
		{ sizeof(uint32), { 1, 0x10002 }, {
			4,
			4, 0, 0, 0, 2, 0, 0, 0,
			1, 0, 0, 0, 2, 0, 1, 0 } },
	};

	for (const FCase& Case : Cases)
	{
		CAPTURE(static_cast<int32>(Case.DataTypeSize));

		FMultiSizeIndexContainer Container;
		CHECK(!Container.IsIndexBufferValid());
		Container.CreateIndexBuffer(Case.DataTypeSize);
		Container.CopyIndexBuffer(Case.Indices);

		TArray<uint8> Bytes;
		FMemoryWriter Writer(Bytes);
		Container.Serialize(Writer, true);
		CHECK(Bytes == Case.Bytes);

		FMultiSizeIndexContainer Loaded;
		FMemoryReader Reader(Case.Bytes);
		Loaded.Serialize(Reader, true);
		CHECK(!Reader.IsError());
		CHECK(Reader.Tell() == Case.Bytes.Num());
		CHECK(Loaded.GetDataTypeSize() == Case.DataTypeSize);
		CHECK(Loaded.GetIndexBuffer()->GetNeedsCPUAccess());

		TArray<uint32> LoadedIndices;
		Loaded.GetIndexBuffer(LoadedIndices);
		CHECK(LoadedIndices == Case.Indices);
	}
}

TEST_CASE("RenderAssets::SkeletalMeshIndices::A streamed container gets its size and count from the metadata", "[RenderAssets][SkeletalMeshIndices]")
{
	FMultiSizeIndexContainer Container;
	Container.RebuildIndexBuffer(sizeof(uint32), { 7, 8, 9 });

	TArray<uint8> Bytes;
	FMemoryWriter Writer(Bytes);
	Container.SerializeMetaData(Writer, false);
	CHECK(Bytes == TArray<uint8>{ 4, 3, 0, 0, 0 });

	FMultiSizeIndexContainer Loaded;
	FMemoryReader Reader(Bytes);
	Loaded.SerializeMetaData(Reader, false);
	CHECK(Reader.Tell() == Bytes.Num());
	CHECK(Loaded.GetDataTypeSize() == sizeof(uint32));
	REQUIRE(Loaded.IsIndexBufferValid());
	CHECK(Loaded.GetIndexBuffer()->Num() == 3);
	CHECK(!Loaded.GetIndexBuffer()->GetNeedsCPUAccess());
}

TEST_CASE("RenderAssets::SkeletalMeshIndices::Rebuilding can change the index size", "[RenderAssets][SkeletalMeshIndices]")
{
	FMultiSizeIndexContainer Container;
	Container.RebuildIndexBuffer(sizeof(uint16), { 1, 2, 3 });
	CHECK(Container.GetDataTypeSize() == sizeof(uint16));
	CHECK(Container.GetIndexBuffer()->GetResourceDataSize() == 3 * sizeof(uint16));

	const TArray<uint32> LargeIndices = { 0x12345, 4 };
	Container.RebuildIndexBuffer(sizeof(uint32), LargeIndices);
	CHECK(Container.GetDataTypeSize() == sizeof(uint32));
	CHECK(Container.GetIndexBuffer()->GetResourceDataSize() == 2 * sizeof(uint32));

	TArray<uint32> Indices;
	Container.GetIndexBuffer(Indices);
	CHECK(Indices == LargeIndices);

	// Copying keeps the size and replaces the old indices
	Container.CopyIndexBuffer({ 5 });
	Container.GetIndexBuffer(Indices);
	CHECK(Indices == TArray<uint32>{ 5 });
	CHECK(Container.GetDataTypeSize() == sizeof(uint32));
}

} // namespace UE::RenderAssets::Tests

#endif // WITH_LOW_LEVEL_TESTS
