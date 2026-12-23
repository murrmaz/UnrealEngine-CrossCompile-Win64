// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "AI/Navigation/NavCollisionBase.h"
#include "CoreMinimal.h"
#include "Engine/StaticMesh.h"
#include "Engine/StaticMeshSocket.h"
#include "Misc/AutomationTest.h"
#include "PhysicsEngine/BodySetup.h"
#include "Serialization/ArchiveCountMem.h"
#include "Serialization/ObjectReader.h"
#include "Serialization/ObjectWriter.h"
#include "StaticMeshEditorData.h"
#include "StaticMeshEngineData.h"
#include "StripDataFlags.h"
#include "UObject/EditorObjectVersion.h"
#include "UObject/FortniteMainBranchObjectVersion.h"
#include "UObject/FrameworkObjectVersion.h"
#include "UObject/Package.h"
#include "UObject/ReleaseObjectVersion.h"
#include "UObject/RenderingObjectVersion.h"
#include "UObject/UE5MainStreamObjectVersion.h"
#include "UObject/UE5ReleaseStreamObjectVersion.h"

#if WITH_DEV_AUTOMATION_TESTS

namespace UE::Private::StaticMeshEngineDataSerializeTest
{

// A mesh with the members of UStaticMesh's own stream set, so a change in their order changes the bytes. It has no speed tree wind: the wind
// is written after them, as a flag that says whether there is one.
UStaticMesh* CreateMesh(int32 NumSourceModels)
{
	UStaticMesh* Mesh = NewObject<UStaticMesh>(GetTransientPackage(), NAME_None, RF_Transient);
	Mesh->GetPartial<FStaticMeshEngineData>().SetBodySetup(NewObject<UBodySetup>(Mesh));
	Mesh->GetPartial<FStaticMeshEngineData>().SetNavCollision(UNavCollisionBase::ConstructNew(*Mesh));
	Mesh->SetLightingGuid(FGuid(1, 2, 3, 4));
	for (const TCHAR* SocketName : { TEXT("SocketA"), TEXT("SocketB") })
	{
		UStaticMeshSocket* Socket = NewObject<UStaticMeshSocket>(Mesh);
		Socket->SocketName = SocketName;
		Mesh->Sockets.Add(Socket);
	}
	Mesh->GetPartial<FStaticMeshEditorData>().SetNumSourceModels(NumSourceModels);
	return Mesh;
}

// Writes what UStaticMesh::Serialize writes when it saves the mesh outside a cook, in the same order, from the mesh's members. It is kept
// apart from UStaticMesh::Serialize, so its lines can't move with them: the bytes of a mesh that saves its parts in another order differ.
void WriteExpectedStream(UStaticMesh& Mesh, FArchive& Ar)
{
	Mesh.UStreamableRenderAsset::Serialize(Ar);

	Ar.UsingCustomVersion(FEditorObjectVersion::GUID);
	Ar.UsingCustomVersion(FFrameworkObjectVersion::GUID);
	Ar.UsingCustomVersion(FRenderingObjectVersion::GUID);
	Ar.UsingCustomVersion(FReleaseObjectVersion::GUID);
	Ar.UsingCustomVersion(FUE5MainStreamObjectVersion::GUID);
	Ar.UsingCustomVersion(FUE5ReleaseStreamObjectVersion::GUID);
	Ar.UsingCustomVersion(FFortniteMainBranchObjectVersion::GUID);

	FStripDataFlags StripFlags(Ar);
	bool bCooked = Ar.IsCooking();
	Ar << bCooked;

	UBodySetup* BodySetup = Mesh.GetPartial<FStaticMeshEngineData>().GetBodySetup();
	Ar << BodySetup;
	UNavCollisionBase* NavCollision = Mesh.GetPartial<FStaticMeshEngineData>().GetNavCollision();
	Ar << NavCollision;
	if (Ar.IsCountingMemory())
	{
		// The collision counts as memory of the mesh
		BodySetup->Serialize(Ar);
		NavCollision->Serialize(Ar);
	}
	FGuid LightingGuid = Mesh.GetLightingGuid();
	Ar << LightingGuid;
	Ar << Mesh.Sockets;
	// The source models' bulk data writes nothing when saving, and the render data is only in a cooked stream

	check(!Mesh.SpeedTreeWind.IsValid());
	bool bHasSpeedTreeWind = false;
	Ar << bHasSpeedTreeWind;
	Ar << Mesh.GetStaticMaterials();
}

} // UE::Private::StaticMeshEngineDataSerializeTest

/**
 * UStaticMesh::Serialize writes the collision, navigation, lighting guid, sockets and source models between the stream's flags and the speed
 * tree wind, in that order, and reads them back. Pins the bytes of the stream, so that moving its parts can't reorder them.
 */
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FStaticMeshEngineDataSerializeTest, "Editor.Meshes.StaticMesh.EngineDataSerialize", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FStaticMeshEngineDataSerializeTest::RunTest(const FString& Parameters)
{
	using namespace UE::Private::StaticMeshEngineDataSerializeTest;

	for (const int32 NumSourceModels : { 0, 1 })
	{
		UStaticMesh* Mesh = CreateMesh(NumSourceModels);
		if (!TestNotNull(TEXT("The mesh has navigation collision"), Mesh->GetPartial<FStaticMeshEngineData>().GetNavCollision()))
		{
			return false;
		}

		// The expected stream is written first, from the mesh as it was set up
		TArray<uint8> ExpectedBytes;
		FObjectWriter ExpectedWriter(ExpectedBytes);
		WriteExpectedStream(*Mesh, ExpectedWriter);

		TArray<uint8> Bytes;
		FObjectWriter Writer(Bytes);
		Mesh->Serialize(Writer);

		TestEqual(FString::Printf(TEXT("Size of the stream with %d source models"), NumSourceModels), Bytes.Num(), ExpectedBytes.Num());
		TestTrue(FString::Printf(TEXT("Bytes of the stream with %d source models"), NumSourceModels), Bytes == ExpectedBytes);

		// Counting memory includes the collision objects
		FArchiveCountMem ExpectedCount(nullptr);
		WriteExpectedStream(*Mesh, ExpectedCount);
		FArchiveCountMem Count(nullptr);
		Mesh->Serialize(Count);
		TestTrue(FString::Printf(TEXT("Counted memory with %d source models"), NumSourceModels), Count.GetNum() == ExpectedCount.GetNum() && Count.GetMax() == ExpectedCount.GetMax());
		TestTrue(TEXT("The collision is counted"), Count.GetNum() > 0);

		if (NumSourceModels == 0)
		{
			UStaticMesh* Loaded = NewObject<UStaticMesh>(GetTransientPackage(), NAME_None, RF_Transient);
			FObjectReader Reader(Bytes);
			Reader.SetCustomVersions(Writer.GetCustomVersions());
			Loaded->Serialize(Reader);

			TestFalse(TEXT("The stream reads without error"), Reader.IsError());
			TestEqual(TEXT("The whole stream is read"), Reader.Tell(), int64(Bytes.Num()));
			TestTrue(TEXT("The body setup is read"), Loaded->GetPartial<FStaticMeshEngineData>().GetBodySetup() == Mesh->GetPartial<FStaticMeshEngineData>().GetBodySetup());
			TestTrue(TEXT("The navigation collision is read"), Loaded->GetPartial<FStaticMeshEngineData>().GetNavCollision() == Mesh->GetPartial<FStaticMeshEngineData>().GetNavCollision());
			TestEqual(TEXT("The lighting guid is read"), Loaded->GetLightingGuid(), Mesh->GetLightingGuid());
			TestTrue(TEXT("The sockets are read"), Loaded->Sockets == Mesh->Sockets);
			TestFalse(TEXT("No speed tree wind is read"), Loaded->SpeedTreeWind.IsValid());
		}
	}
	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
