// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#if WITH_LOW_LEVEL_TESTS

#include "Engine/StaticMaterial.h"
#include "Serialization/MemoryReader.h"
#include "Serialization/MemoryWriter.h"
#include "TestHarness.h"
#include "UObject/RenderingObjectVersion.h"

namespace UE::RenderAssets::Tests
{

// A static mesh's material slots are in every saved and cooked static mesh. The slots here have no materials, and these
// archives write nothing for an object pointer, so the bytes are the names, the UV data and their order.

class FSlotWriter final : public FMemoryWriter
{
public:
	using FMemoryWriter::FMemoryWriter;
	using FMemoryWriter::operator<<;

	virtual FArchive& operator<<(FObjectPtr& Value) override
	{
		return *this;
	}
};

class FSlotReader final : public FMemoryReader
{
public:
	using FMemoryReader::FMemoryReader;
	using FMemoryReader::operator<<;

	virtual FArchive& operator<<(FObjectPtr& Value) override
	{
		Value = nullptr;
		return *this;
	}
};

static FStaticMaterial MakeStaticMaterialSlot()
{
	FStaticMaterial Slot(nullptr, TEXT("Body")
#if WITH_EDITORONLY_DATA
		, TEXT("BodyImported")
#endif
	);
	Slot.UVChannelData = FMeshUVChannelInfo(2.0f);
	Slot.UVChannelData.LocalUVDensities[3] = 5.0f;
	return Slot;
}

// The bytes the slot is expected to have, written field by field in their order
static TArray<uint8> WriteStaticMaterialFields(FStaticMaterial& Slot, bool bWithEditorData)
{
	TArray<uint8> Bytes;
	FSlotWriter Writer(Bytes);
	Writer << Slot.MaterialSlotName;
#if WITH_EDITORONLY_DATA
	if (bWithEditorData)
	{
		Writer << Slot.ImportedMaterialSlotName;
	}
#endif
	Writer << Slot.UVChannelData;
	return Bytes;
}

TEST_CASE("RenderAssets::StaticMaterial::Slots serialize their fields in a fixed order", "[RenderAssets][StaticMaterial]")
{
	SECTION("Without editor data the imported slot name is left out")
	{
		// A cooked game reads slots without the imported name; writing it there would shift every field after it
		FStaticMaterial Slot = MakeStaticMaterialSlot();
		TArray<uint8> Bytes;
		FSlotWriter Writer(Bytes);
		Writer.SetFilterEditorOnly(true);
		Writer << Slot;
		CHECK(Bytes == WriteStaticMaterialFields(Slot, /*bWithEditorData*/ false));
	}

#if WITH_EDITORONLY_DATA
	SECTION("With editor data the imported slot name follows the slot name")
	{
		// Editor packages keep the imported name between the slot name and the UV data
		FStaticMaterial Slot = MakeStaticMaterialSlot();
		TArray<uint8> Bytes;
		FSlotWriter Writer(Bytes);
		Writer << Slot;
		CHECK(Bytes == WriteStaticMaterialFields(Slot, /*bWithEditorData*/ true));
	}
#endif
}

TEST_CASE("RenderAssets::StaticMaterial::Slots load what they saved", "[RenderAssets][StaticMaterial]")
{
	SECTION("A slot round trips")
	{
		// A save/load mismatch would misread every slot after the first
		FStaticMaterial Saved = MakeStaticMaterialSlot();
		TArray<uint8> Bytes;
		FSlotWriter Writer(Bytes);
		Writer << Saved;

		FStaticMaterial Loaded;
		FSlotReader Reader(Bytes);
		Reader.SetCustomVersions(Writer.GetCustomVersions());
		Reader << Loaded;
		CHECK(Reader.Tell() == Bytes.Num());
		CHECK((Loaded == Saved));
		CHECK(Loaded.UVChannelData.bInitialized);
		CHECK(Loaded.UVChannelData.LocalUVDensities[0] == 2.0f);
		CHECK(Loaded.UVChannelData.LocalUVDensities[3] == 5.0f);
	}

	SECTION("Packages saved before the UV data was added load without it")
	{
		// Old static meshes have no UV data in their slots; reading it anyway would read past the slot
		FStaticMaterial Saved = MakeStaticMaterialSlot();
		TArray<uint8> Bytes;
		FSlotWriter Writer(Bytes);
		Writer << Saved.MaterialSlotName;
#if WITH_EDITORONLY_DATA
		Writer << Saved.ImportedMaterialSlotName;
#endif
		// The next slot's bytes follow; an old slot must stop before them
		const int64 EndOfSlot = Bytes.Num();
		Bytes.AddUninitialized(32);
		FMemory::Memset(Bytes.GetData() + EndOfSlot, 0x01, 32);

		FStaticMaterial Loaded;
		FSlotReader Reader(Bytes);
		Reader.SetCustomVersion(FRenderingObjectVersion::GUID, FRenderingObjectVersion::TextureStreamingMeshUVChannelData - 1, TEXT("Rendering"));
		Reader << Loaded;
		CHECK(Reader.Tell() == EndOfSlot);
		CHECK(Loaded.MaterialSlotName == Saved.MaterialSlotName);
		CHECK(!Loaded.UVChannelData.bInitialized);
	}
}

TEST_CASE("RenderAssets::StaticMaterial::Slot arrays serialize with or without their editor-only fields", "[RenderAssets][StaticMaterial]")
{
	TArray<FStaticMaterial> Slots = { MakeStaticMaterialSlot(), MakeStaticMaterialSlot() };

	SECTION("Without editor-only fields the bytes are those of a filtered archive")
	{
		TArray<uint8> Expected;
		FSlotWriter ExpectedWriter(Expected);
		ExpectedWriter.SetFilterEditorOnly(true);
		ExpectedWriter << Slots;

		TArray<uint8> Bytes;
		FSlotWriter Writer(Bytes);
		FStaticMaterial::SerializeArray(Writer, Slots, /*bEditorOnlyFields*/ false);
		CHECK(Bytes == Expected);

		// An automatic optional package of a cook is loaded unfiltered but holds no imported slot names
		TArray<FStaticMaterial> Loaded;
		FSlotReader Reader(Bytes);
		Reader.SetCustomVersions(Writer.GetCustomVersions());
		Reader.SetFilterEditorOnly(false);
		FStaticMaterial::SerializeArray(Reader, Loaded, /*bEditorOnlyFields*/ false);
		CHECK(!Reader.IsError());
		CHECK(Reader.Tell() == Bytes.Num());
		REQUIRE(Loaded.Num() == 2);
		CHECK(Loaded[1].MaterialSlotName == Slots[1].MaterialSlotName);
		CHECK(Loaded[1].UVChannelData.LocalUVDensities[3] == 5.0f);
	}

#if WITH_EDITORONLY_DATA
	SECTION("With editor-only fields the bytes are those of an unfiltered archive")
	{
		TArray<uint8> Expected;
		FSlotWriter ExpectedWriter(Expected);
		ExpectedWriter << Slots;

		TArray<uint8> Bytes;
		FSlotWriter Writer(Bytes);
		FStaticMaterial::SerializeArray(Writer, Slots, /*bEditorOnlyFields*/ true);
		CHECK(Bytes == Expected);

		TArray<FStaticMaterial> Loaded;
		FSlotReader Reader(Bytes);
		Reader.SetCustomVersions(Writer.GetCustomVersions());
		FStaticMaterial::SerializeArray(Reader, Loaded, /*bEditorOnlyFields*/ true);
		CHECK(Reader.Tell() == Bytes.Num());
		REQUIRE(Loaded.Num() == 2);
		CHECK((Loaded[0] == Slots[0]));
	}
#endif
}

TEST_CASE("RenderAssets::StaticMaterial::Slot names and equality", "[RenderAssets][StaticMaterial]")
{
	const FStaticMaterial Slot(nullptr, TEXT("Body"));
	CHECK(Slot.MaterialSlotName == FName(TEXT("Body")));
	CHECK(Slot.MaterialInterface == nullptr);
	CHECK(Slot.OverlayMaterialInterface == nullptr);

#if WITH_EDITORONLY_DATA
	// Reimport matches slots by their imported name, which defaults to the slot name
	CHECK(Slot.ImportedMaterialSlotName == FName(TEXT("Body")));

	// Two slots that differ only in their imported name are different slots to reimport
	const FStaticMaterial Renamed(nullptr, TEXT("Body"), TEXT("Other"));
	CHECK(!(Slot == Renamed));
#endif
	CHECK((Slot == FStaticMaterial(nullptr, TEXT("Body"))));
	CHECK(!(Slot == FStaticMaterial(nullptr, TEXT("Head"))));
}

} // namespace UE::RenderAssets::Tests

#endif // WITH_LOW_LEVEL_TESTS
