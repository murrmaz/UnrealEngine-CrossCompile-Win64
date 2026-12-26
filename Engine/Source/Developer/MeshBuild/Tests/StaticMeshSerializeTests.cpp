// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

// A static mesh's stream without Engine, whose extension owns two object references in it. The tests are here and not in RenderAssets
// because UStaticMesh::Serialize needs this module's editor data partial in builds with editor-only data. The editor test
// Editor.Meshes.StaticMesh.Extension.Serialize pins the same place in the stream with Engine.

#if WITH_LOW_LEVEL_TESTS && !WITH_ENGINE

#include "Engine/StaticMesh.h"
#include "Engine/StaticMeshExtension.h"
#include "Serialization/ObjectReader.h"
#include "Serialization/ObjectWriter.h"
#include "TestHarness.h"
#include "UObject/ObjectVersion.h"
#include "UObject/Package.h"
#include "UObject/StrongObjectPtr.h"

// The test finds the references by the lighting guid that follows them, which a mesh only keeps with editor-only data.
#if WITH_EDITORONLY_DATA

namespace UE::MeshBuild::Tests
{

namespace StaticMeshSerializeTest
{

/** Finds the object references written one after the other right before a guid. */
class FReferenceWriter : public FObjectWriter
{
public:
	FReferenceWriter(TArray<uint8>& InBytes, const FGuid& InGuid)
		: FObjectWriter(InBytes)
		, Guid(InGuid)
	{
	}

	using FObjectWriter::operator<<;

	virtual FArchive& operator<<(UObject*& Object) override
	{
		if (Tell() != End)
		{
			References.Reset();
			Start = Tell();
		}
		FObjectWriter::operator<<(Object);
		References.Add(Object);
		End = Tell();
		return *this;
	}

	virtual void Serialize(void* Data, int64 Num) override
	{
		// A guid is written as its four integers
		if (Num == sizeof(Guid.A) && FMemory::Memcmp(Data, &Guid.A, sizeof(Guid.A)) == 0)
		{
			++NumGuids;
			if (Tell() == End)
			{
				ReferencesBeforeGuid = References;
				ReferencesBeforeGuidStart = Start;
			}
		}
		FObjectWriter::Serialize(Data, Num);
	}

	int32 NumGuids = 0;
	TArray<UObject*> ReferencesBeforeGuid;
	int64 ReferencesBeforeGuidStart = INDEX_NONE;

private:
	FGuid Guid;
	TArray<UObject*> References;
	int64 Start = INDEX_NONE;
	int64 End = INDEX_NONE;
};

TArray<uint8> Save(UStaticMesh& Mesh)
{
	TArray<uint8> Bytes;
	FObjectWriter Writer(Bytes);
	Mesh.Serialize(Writer);
	return Bytes;
}

} // namespace StaticMeshSerializeTest

TEST_CASE("MeshBuild::StaticMeshSerialize::A mesh without an extension drops the references reserved for it", "[MeshBuild][StaticMeshSerialize]")
{
	using namespace StaticMeshSerializeTest;

	const FGuid LightingGuid(0x11223344, 0x55667788, 0x99aabbcc, 0xddeeff01);
	const FName SlotName(TEXT("StaticMeshSerializeTestSlot"));

	TStrongObjectPtr<UStaticMesh> Mesh(NewObject<UStaticMesh>(GetTransientPackage(), NAME_None, RF_Transient));
	REQUIRE(Mesh);
	REQUIRE(Cast<IStaticMeshExtension>(Mesh.Get()) == nullptr);
	Mesh->SetLightingGuid(LightingGuid);
	// The materials are at the end of the stream
	Mesh->SetStaticMaterials({ FStaticMaterial(nullptr, SlotName) });

	// A save writes exactly two references right before the lighting guid, both null
	TArray<uint8> SavedBytes;
	FReferenceWriter Writer(SavedBytes, LightingGuid);
	Mesh->Serialize(Writer);
	REQUIRE(Writer.NumGuids == 1);
	REQUIRE(Writer.ReferencesBeforeGuid == TArray<UObject*>({ nullptr, nullptr }));

	// The version before VER_UE4_STATIC_MESH_STORE_NAV_COLLISION has one
	TArray<uint8> OldBytes;
	FReferenceWriter OldWriter(OldBytes, LightingGuid);
	OldWriter.SetUEVer(FPackageFileVersion::CreateUE4Version(VER_UE4_STATIC_MESH_STORE_NAV_COLLISION - 1));
	// Property tags can't be saved in an old version, and unversioned properties have none
	OldWriter.SetUseUnversionedPropertySerialization(true);
	Mesh->Serialize(OldWriter);
	REQUIRE(OldWriter.NumGuids == 1);
	CHECK(OldWriter.ReferencesBeforeGuid == TArray<UObject*>({ nullptr }));

	// The same stream as an extension would have saved it, with two objects
	TStrongObjectPtr<UStaticMesh> First(NewObject<UStaticMesh>(GetTransientPackage(), NAME_None, RF_Transient));
	TStrongObjectPtr<UStaticMesh> Second(NewObject<UStaticMesh>(GetTransientPackage(), NAME_None, RF_Transient));
	UObject* FirstObject = First.Get();
	UObject* SecondObject = Second.Get();
	TArray<uint8> ObjectReferences;
	FObjectWriter ObjectReferencesWriter(ObjectReferences);
	ObjectReferencesWriter << FirstObject << SecondObject;
	TArray<uint8> ExtensionBytes = SavedBytes;
	FMemory::Memcpy(ExtensionBytes.GetData() + Writer.ReferencesBeforeGuidStart, ObjectReferences.GetData(), ObjectReferences.Num());
	REQUIRE(ExtensionBytes != SavedBytes);

	// A load reads past them: what follows is read from the right place, up to the end of the stream
	TStrongObjectPtr<UStaticMesh> Loaded(NewObject<UStaticMesh>(GetTransientPackage(), NAME_None, RF_Transient));
	FObjectReader Reader(ExtensionBytes);
	Loaded->Serialize(Reader);
	CHECK_FALSE(Reader.IsError());
	CHECK(Reader.AtEnd());
	CHECK(Loaded->GetLightingGuid() == LightingGuid);
	REQUIRE(Loaded->GetStaticMaterials().Num() == 1);
	CHECK(Loaded->GetStaticMaterials()[0].MaterialSlotName == SlotName);

	// ... and the next save writes null references again
	CHECK(Save(*Loaded) == SavedBytes);
}

} // namespace UE::MeshBuild::Tests

#endif // WITH_EDITORONLY_DATA

#endif // WITH_LOW_LEVEL_TESTS && !WITH_ENGINE
