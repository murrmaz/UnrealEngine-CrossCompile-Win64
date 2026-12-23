// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "AI/Navigation/NavCollisionBase.h"
#include "CoreMinimal.h"
#include "Engine/StaticMesh.h"
#include "Interfaces/Interface_CollisionDataProvider.h"
#include "MaterialDomain.h"
#include "Materials/Material.h"
#include "Misc/AutomationTest.h"
#include "Misc/ConfigCacheIni.h"
#include "Misc/ScopeExit.h"
#include "Misc/StringOutputDevice.h"
#include "PhysicsEngine/BodySetup.h"
#include "Serialization/CookedPropertyOrder.h"
#include "Serialization/ObjectReader.h"
#include "Serialization/ObjectWriter.h"
#include "StaticMeshCompiler.h"
#include "StaticMeshDescription.h"
#include "StaticMeshEditorData.h"
#include "StaticMeshEngineData.h"
#include "UnrealExporter.h"
#include "UObject/Package.h"
#include "UObject/UObjectGlobals.h"
#include "UObject/UnrealType.h"

#if WITH_DEV_AUTOMATION_TESTS

namespace UE::Private::StaticMeshEngineDataTest
{

// A built cube with collision enabled on its section, so that it has triangle data to give physics.
UStaticMesh* CreateBuiltCube()
{
	const FName MaterialSlotName(TEXT("TestMaterialSlot"));

	UStaticMesh* StaticMesh = NewObject<UStaticMesh>(GetTransientPackage(), NAME_None, RF_Transient);
	StaticMesh->GetStaticMaterials().Add(FStaticMaterial(UMaterial::GetDefaultMaterial(MD_Surface), MaterialSlotName, MaterialSlotName));
	FStaticMeshEditorData& EditorData = StaticMesh->GetPartial<FStaticMeshEditorData>();
	EditorData.SetNumSourceModels(1);

	UStaticMeshDescription* StaticMeshDescription = UStaticMesh::CreateStaticMeshDescription();
	const FPolygonGroupID PolygonGroupID = StaticMeshDescription->CreatePolygonGroup();
	StaticMeshDescription->SetPolygonGroupMaterialSlotName(PolygonGroupID, MaterialSlotName);
	FPolygonID PolygonIDs[6];
	StaticMeshDescription->CreateCube(FVector::ZeroVector, FVector(50.0), PolygonGroupID,
		PolygonIDs[0], PolygonIDs[1], PolygonIDs[2], PolygonIDs[3], PolygonIDs[4], PolygonIDs[5]);
	FMeshDescription* MeshDescription = EditorData.CreateMeshDescription(0);
	*MeshDescription = StaticMeshDescription->GetMeshDescription();
	EditorData.CommitMeshDescription(0);

	UStaticMesh::FBuildParameters BuildParameters;
	BuildParameters.bInSilent = true;
	StaticMesh->Build(BuildParameters);
	FStaticMeshCompilingManager::Get().FinishCompilation({ StaticMesh });
	return StaticMesh;
}

// The property of UStaticMesh with the given name, and the value it reads from Mesh.
template <typename PropertyType>
PropertyType* FindMeshProperty(FAutomationTestBase& Test, FName Name)
{
	PropertyType* Property = FindFProperty<PropertyType>(UStaticMesh::StaticClass(), Name);
	Test.TestNotNull(*FString::Printf(TEXT("%s is a property of UStaticMesh"), *Name.ToString()), Property);
	return Property;
}

// What a copy of a mesh holds where the source holds a subobject
enum class ESubobjectCopy : uint8
{
	Null,		// nothing
	Shared,		// the source's own subobject
	New,		// a new object inside the copy
	Other,		// something else
};

const TCHAR* LexToString(ESubobjectCopy Value)
{
	switch (Value)
	{
	case ESubobjectCopy::Null:		return TEXT("null");
	case ESubobjectCopy::Shared:	return TEXT("shared with the source");
	case ESubobjectCopy::New:		return TEXT("a new object in the copy");
	default:						return TEXT("other");
	}
}

ESubobjectCopy ClassifyCopy(const UObject* SourceSubobject, const UObject* CopySubobject, const UObject* Copy)
{
	if (!CopySubobject)
	{
		return ESubobjectCopy::Null;
	}
	if (CopySubobject == SourceSubobject)
	{
		return ESubobjectCopy::Shared;
	}
	return CopySubobject->IsInOuter(Copy) ? ESubobjectCopy::New : ESubobjectCopy::Other;
}

// How each way of copying a mesh treats its body setup and nav collision
struct FCopyOutcome
{
	ESubobjectCopy DuplicateBodySetup = ESubobjectCopy::Other;
	ESubobjectCopy DuplicateNavCollision = ESubobjectCopy::Other;
	ESubobjectCopy PIEBodySetup = ESubobjectCopy::Other;
	ESubobjectCopy PIENavCollision = ESubobjectCopy::Other;
	ESubobjectCopy MemoryDuplicateBodySetup = ESubobjectCopy::Other;
	ESubobjectCopy MemoryDuplicateNavCollision = ESubobjectCopy::Other;
	ESubobjectCopy TransactionBodySetup = ESubobjectCopy::Other;
	ESubobjectCopy TransactionNavCollision = ESubobjectCopy::Other;
	bool bCopyTextHasBodySetup = true;
	bool bCopyTextHasNavCollision = true;
};

// Serializes Source into Target through in-memory archives, as UEngine::CopyPropertiesForUnrelatedObjects does with bPerformDuplication
// (PPF_Duplicate on archives that are not persistent) and the transaction buffer does (transacting archives that are not persistent).
void CopyThroughMemory(UStaticMesh* Source, UStaticMesh* Target, uint32 PortFlags, bool bTransacting)
{
	TArray<uint8> Bytes;
	{
		FObjectWriter Writer(Bytes);
		Writer.SetPortFlags(PortFlags);
		Writer.SetIsTransacting(bTransacting);
		check(!Writer.IsPersistent());
		Source->Serialize(Writer);
	}
	{
		FObjectReader Reader(Bytes);
		Reader.SetPortFlags(PortFlags);
		Reader.SetIsTransacting(bTransacting);
		Target->Serialize(Reader);
	}
}

bool CopyTextHasProperty(const FString& Text, const TCHAR* PropertyName)
{
	TArray<FString> Lines;
	Text.ParseIntoArrayLines(Lines);
	const FString Prefix = FString(PropertyName) + TEXT("=");
	return Lines.ContainsByPredicate([&Prefix](const FString& Line) { return Line.TrimStart().StartsWith(Prefix); });
}

FCopyOutcome CopyMesh(UStaticMesh* Source)
{
	const UBodySetup* SourceBodySetup = Source->GetPartial<FStaticMeshEngineData>().GetBodySetup();
	const UNavCollisionBase* SourceNavCollision = Source->GetPartial<FStaticMeshEngineData>().GetNavCollision();
	FCopyOutcome Outcome;

	UStaticMesh* Duplicate = DuplicateObject(Source, GetTransientPackage());
	Outcome.DuplicateBodySetup = ClassifyCopy(SourceBodySetup, Duplicate->GetPartial<FStaticMeshEngineData>().GetBodySetup(), Duplicate);
	Outcome.DuplicateNavCollision = ClassifyCopy(SourceNavCollision, Duplicate->GetPartial<FStaticMeshEngineData>().GetNavCollision(), Duplicate);

	FObjectDuplicationParameters PIEParameters(Source, GetTransientPackage());
	PIEParameters.PortFlags |= PPF_DuplicateForPIE;
	PIEParameters.DuplicateMode = EDuplicateMode::PIE;
	UStaticMesh* PIEDuplicate = CastChecked<UStaticMesh>(StaticDuplicateObjectEx(PIEParameters));
	Outcome.PIEBodySetup = ClassifyCopy(SourceBodySetup, PIEDuplicate->GetPartial<FStaticMeshEngineData>().GetBodySetup(), PIEDuplicate);
	Outcome.PIENavCollision = ClassifyCopy(SourceNavCollision, PIEDuplicate->GetPartial<FStaticMeshEngineData>().GetNavCollision(), PIEDuplicate);

	UStaticMesh* MemoryDuplicate = DuplicateObject(Source, GetTransientPackage());
	CopyThroughMemory(Source, MemoryDuplicate, PPF_Duplicate, /*bTransacting*/ false);
	Outcome.MemoryDuplicateBodySetup = ClassifyCopy(SourceBodySetup, MemoryDuplicate->GetPartial<FStaticMeshEngineData>().GetBodySetup(), MemoryDuplicate);
	Outcome.MemoryDuplicateNavCollision = ClassifyCopy(SourceNavCollision, MemoryDuplicate->GetPartial<FStaticMeshEngineData>().GetNavCollision(), MemoryDuplicate);

	UStaticMesh* TransactionCopy = DuplicateObject(Source, GetTransientPackage());
	CopyThroughMemory(Source, TransactionCopy, PPF_None, /*bTransacting*/ true);
	Outcome.TransactionBodySetup = ClassifyCopy(SourceBodySetup, TransactionCopy->GetPartial<FStaticMeshEngineData>().GetBodySetup(), TransactionCopy);
	Outcome.TransactionNavCollision = ClassifyCopy(SourceNavCollision, TransactionCopy->GetPartial<FStaticMeshEngineData>().GetNavCollision(), TransactionCopy);

	// Copy in the editor exports text with PPF_Copy, against the archetype. The source's subobjects differ from the CDO's (none)
	FStringOutputDevice CopyText;
	UStaticMesh* Defaults = GetMutableDefault<UStaticMesh>();
	ExportProperties(nullptr, CopyText, UStaticMesh::StaticClass(), (uint8*)Source, 0, UStaticMesh::StaticClass(), (uint8*)Defaults, Source, PPF_Copy | PPF_Delimited);
	Outcome.bCopyTextHasBodySetup = CopyTextHasProperty(CopyText, TEXT("BodySetup"));
	Outcome.bCopyTextHasNavCollision = CopyTextHasProperty(CopyText, TEXT("NavCollision"));
	return Outcome;
}

} // namespace UE::Private::StaticMeshEngineDataTest

/**
 * The members that moved into UStaticMesh's Engine partial are still properties of UStaticMesh with the same names and flags, the accessors
 * read and write the memory those properties describe, and the constructor's defaults still apply.
 */
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FStaticMeshEngineDataMembersTest, "Editor.Meshes.StaticMesh.EngineDataMembers", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FStaticMeshEngineDataMembersTest::RunTest(const FString& Parameters)
{
	using namespace UE::Private::StaticMeshEngineDataTest;

	UStaticMesh* Mesh = NewObject<UStaticMesh>(GetTransientPackage(), NAME_None, RF_Transient);
	UTEST_EQUAL(TEXT("The constructor sets the light map resolution, after the partial was constructed"), Mesh->GetPartial<FStaticMeshEngineData>().GetLightMapResolution(), 4);
	UTEST_EQUAL(TEXT("The CDO has the same default"), GetDefault<UStaticMesh>()->GetPartial<FStaticMeshEngineData>().GetLightMapResolution(), 4);

	UTEST_EQUAL(TEXT("GetLightMapResolutionName"), FStaticMeshEngineData::GetLightMapResolutionName(), FName(TEXT("LightMapResolution")));
	UTEST_EQUAL(TEXT("GetLightMapCoordinateIndexName"), FStaticMeshEngineData::GetLightMapCoordinateIndexName(), FName(TEXT("LightMapCoordinateIndex")));
	UTEST_EQUAL(TEXT("GetBodySetupName"), FStaticMeshEngineData::GetBodySetupName(), FName(TEXT("BodySetup")));

	FIntProperty* LightMapResolution = FindMeshProperty<FIntProperty>(*this, FStaticMeshEngineData::GetLightMapResolutionName());
	FIntProperty* LightMapCoordinateIndex = FindMeshProperty<FIntProperty>(*this, FStaticMeshEngineData::GetLightMapCoordinateIndexName());
	FObjectPropertyBase* BodySetup = FindMeshProperty<FObjectPropertyBase>(*this, FStaticMeshEngineData::GetBodySetupName());
	FObjectPropertyBase* NavCollision = FindMeshProperty<FObjectPropertyBase>(*this, TEXT("NavCollision"));
	FBoolProperty* CustomizedCollision = FindMeshProperty<FBoolProperty>(*this, TEXT("bCustomizedCollision"));
	if (!LightMapResolution || !LightMapCoordinateIndex || !BodySetup || !NavCollision || !CustomizedCollision)
	{
		return false;
	}

	// The accessors and the properties are the same memory
	Mesh->GetPartial<FStaticMeshEngineData>().SetLightMapResolution(64);
	UTEST_EQUAL(TEXT("LightMapResolution: the property reads what the setter wrote"), LightMapResolution->GetPropertyValue_InContainer(Mesh), 64);
	LightMapResolution->SetPropertyValue_InContainer(Mesh, 128);
	UTEST_EQUAL(TEXT("LightMapResolution: the getter reads what the property wrote"), Mesh->GetPartial<FStaticMeshEngineData>().GetLightMapResolution(), 128);

	Mesh->GetPartial<FStaticMeshEngineData>().SetLightMapCoordinateIndex(2);
	UTEST_EQUAL(TEXT("LightMapCoordinateIndex: the property reads what the setter wrote"), LightMapCoordinateIndex->GetPropertyValue_InContainer(Mesh), 2);

	UBodySetup* NewBodySetup = NewObject<UBodySetup>(Mesh);
	Mesh->GetPartial<FStaticMeshEngineData>().SetBodySetup(NewBodySetup);
	UTEST_EQUAL(TEXT("BodySetup: the property reads what the setter wrote"), BodySetup->GetObjectPropertyValue_InContainer(Mesh), (UObject*)NewBodySetup);

	UNavCollisionBase* NewNavCollision = UNavCollisionBase::ConstructNew(*Mesh);
	UTEST_NOT_NULL(TEXT("A nav collision is constructed"), NewNavCollision);
	Mesh->GetPartial<FStaticMeshEngineData>().SetNavCollision(NewNavCollision);
	UTEST_EQUAL(TEXT("NavCollision: the property reads what the setter wrote"), NavCollision->GetObjectPropertyValue_InContainer(Mesh), (UObject*)NewNavCollision);

	Mesh->GetPartial<FStaticMeshEngineData>().SetCustomizedCollision(true);
	UTEST_TRUE(TEXT("bCustomizedCollision: the property reads what the setter wrote"), CustomizedCollision->GetPropertyValue_InContainer(Mesh));
	CustomizedCollision->SetPropertyValue_InContainer(Mesh, false);
	UTEST_FALSE(TEXT("bCustomizedCollision: the getter reads what the property wrote"), Mesh->GetPartial<FStaticMeshEngineData>().GetCustomizedCollision());

	Mesh->SetLightingGuid(FGuid(1, 2, 3, 4));
	UTEST_EQUAL(TEXT("LightingGuid round trip"), Mesh->GetLightingGuid(), FGuid(1, 2, 3, 4));

	// The specifiers moved with the members
	UTEST_TRUE(TEXT("LightMapResolution is editable"), LightMapResolution->HasAnyPropertyFlags(CPF_Edit));
	UTEST_FALSE(TEXT("LightMapResolution is serialized"), LightMapResolution->HasAnyPropertyFlags(CPF_Transient));
	UTEST_TRUE(TEXT("BodySetup is transient and instanced"), BodySetup->HasAllPropertyFlags(CPF_Transient | CPF_InstancedReference));
	UTEST_TRUE(TEXT("NavCollision is transient and instanced"), NavCollision->HasAllPropertyFlags(CPF_Transient | CPF_InstancedReference));
	UTEST_EQUAL(TEXT("NavCollision is edited under the condition of bHasNavigationData"), NavCollision->GetMetaData(TEXT("EditCondition")), FString(TEXT("bHasNavigationData")));
	UTEST_TRUE(TEXT("bCustomizedCollision is editor-only"), CustomizedCollision->IsEditorOnlyProperty());

	// Duplicating copies the serialized members. The duplicate is built in PostLoad, so it needs a mesh description
	UStaticMesh* Cube = CreateBuiltCube();
	Cube->GetPartial<FStaticMeshEngineData>().SetLightMapResolution(128);
	// Not the value the build left. PostLoad clamps it to the UV channels the cube has: 0 and the light map one
	const int32 CoordinateIndex = Cube->GetPartial<FStaticMeshEngineData>().GetLightMapCoordinateIndex() == 0 ? 1 : 0;
	Cube->GetPartial<FStaticMeshEngineData>().SetLightMapCoordinateIndex(CoordinateIndex);
	Cube->SetLightingGuid(FGuid(1, 2, 3, 4));
	UStaticMesh* Duplicate = DuplicateObject(Cube, GetTransientPackage());
	UTEST_EQUAL(TEXT("A duplicate has the light map resolution"), Duplicate->GetPartial<FStaticMeshEngineData>().GetLightMapResolution(), 128);
	UTEST_EQUAL(TEXT("A duplicate has the light map coordinate index"), Duplicate->GetPartial<FStaticMeshEngineData>().GetLightMapCoordinateIndex(), CoordinateIndex);
	UTEST_EQUAL(TEXT("A duplicate has the lighting guid, which UStaticMesh::Serialize writes"), Duplicate->GetLightingGuid(), FGuid(1, 2, 3, 4));
	return true;
}

/**
 * Casting the mesh to its collision data provider finds the Engine partial and exposes the cube's triangle data.
 */
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FStaticMeshCollisionDataProviderTest, "Editor.Meshes.StaticMesh.CollisionDataProvider", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FStaticMeshCollisionDataProviderTest::RunTest(const FString& Parameters)
{
	using namespace UE::Private::StaticMeshEngineDataTest;

	UStaticMesh* Mesh = CreateBuiltCube();
	UTEST_TRUE(TEXT("The mesh implements the interface"), Mesh->GetClass()->ImplementsInterface(UInterface_CollisionDataProvider::StaticClass()));

	IInterface_CollisionDataProvider* Provider = Cast<IInterface_CollisionDataProvider>(Mesh);
	UTEST_NOT_NULL(TEXT("Cast<IInterface_CollisionDataProvider> finds the provider"), Provider);
	const FImplementedInterface* Implemented = Mesh->GetClass()->Interfaces.FindByPredicate([](const FImplementedInterface& Interface)
	{
		return Interface.Class == UInterface_CollisionDataProvider::StaticClass();
	});
	UTEST_NOT_NULL(TEXT("UStaticMesh lists the interface"), Implemented);
	UTEST_EQUAL(TEXT("The provider is at the offset the class lists for the interface"), (PTRINT)((UPTRINT)Provider - (UPTRINT)Mesh), (PTRINT)Implemented->PointerOffset);
	UTEST_TRUE(TEXT("That offset is in front of the object, where its partials are"), Implemented->PointerOffset < 0);

	const UObject* ConstMesh = Mesh;
	UTEST_EQUAL(TEXT("Cast of a const mesh finds the same provider"), (const void*)Cast<const IInterface_CollisionDataProvider>(ConstMesh), (const void*)Provider);
	UTEST_NOT_NULL(TEXT("The body setup's outer is a provider, which UBodySetup looks for"), Cast<IInterface_CollisionDataProvider>(Mesh->GetPartial<FStaticMeshEngineData>().GetBodySetup()->GetOuter()));

	UTEST_TRUE(TEXT("The provider has triangle data"), Provider->ContainsPhysicsTriMeshData(false));
	IInterface_CollisionDataProvider* PartialProvider = &Mesh->GetPartial<FStaticMeshEngineData>();
	UTEST_TRUE(TEXT("The provider is the Engine partial"), Provider == PartialProvider);
	UTEST_TRUE(TEXT("The provider also has triangle data when using all triangles"), Provider->ContainsPhysicsTriMeshData(true));
	UTEST_TRUE(TEXT("The provider is ready"), Provider->PollAsyncPhysicsTriMeshData(false));
	UTEST_TRUE(TEXT("WantsNegXTriMesh"), Provider->WantsNegXTriMesh());

	FTriMeshCollisionData FromProvider;
	UTEST_TRUE(TEXT("GetPhysicsTriMeshData through the interface"), Provider->GetPhysicsTriMeshData(&FromProvider, false));
	UTEST_EQUAL(TEXT("A cube has 12 triangles"), FromProvider.Indices.Num(), 12);
	UTEST_TRUE(TEXT("The provider returns vertices"), FromProvider.Vertices.Num() > 0);
	UTEST_TRUE(TEXT("Normals are flipped"), FromProvider.bFlipNormals);

	FTriMeshCollisionDataEstimates Estimates;
	UTEST_TRUE(TEXT("GetTriMeshSizeEstimates"), Provider->GetTriMeshSizeEstimates(Estimates, false));
	UTEST_EQUAL(TEXT("Estimated vertices: three per triangle"), Estimates.VerticeCount, (int64)36);

	FString ProviderId;
	Provider->GetMeshId(ProviderId);
	UTEST_FALSE(TEXT("The mesh id is the render data key"), ProviderId.IsEmpty());

	// The section's collision flag is read from the section info map in the editor
	FMeshSectionInfo Info = Mesh->GetSectionInfoMap().Get(0, 0);
	Info.bEnableCollision = false;
	Mesh->GetSectionInfoMap().Set(0, 0, Info);
	UTEST_FALSE(TEXT("Without collision on its only section, the mesh has no triangle data for physics"), Provider->ContainsPhysicsTriMeshData(false));
	UTEST_TRUE(TEXT("All triangle data still counts every section"), Provider->ContainsPhysicsTriMeshData(true));
	return true;
}

/**
 * The [CookedPropertyOrder] lines for UStaticMesh, the same as in FortniteGame/Config/DefaultEngine.ini, put LightMapResolution and
 * LightMapCoordinateIndex back between LightmapUVDensity and StaticMeshPaintSupport, where they were in the cooked order before they moved
 * to the Engine partial, and BodySetup back between DistanceFieldSelfShadowBias and LODForCollision. Partial properties go after the
 * class's own ones, so without the lines they are last.
 */
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FStaticMeshCookedPropertyOrderTest, "Editor.Meshes.StaticMesh.CookedPropertyOrder", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FStaticMeshCookedPropertyOrderTest::RunTest(const FString& Parameters)
{
	const TCHAR* Section = TEXT("CookedPropertyOrder");
	TArray<FString> SavedLines;
	GConfig->GetArray(Section, TEXT("Move"), SavedLines, GEngineIni);

	TArray<FString> Lines = SavedLines;
	Lines.Add(TEXT("(Struct=/Script/Engine.StaticMesh,Property=LightMapResolution,Before=StaticMeshPaintSupport)"));
	Lines.Add(TEXT("(Struct=/Script/Engine.StaticMesh,Property=LightMapCoordinateIndex,Before=StaticMeshPaintSupport)"));
	Lines.Add(TEXT("(Struct=/Script/Engine.StaticMesh,Property=BodySetup,Before=LODForCollision)"));
	Lines.Add(TEXT("(Struct=/Script/Engine.StaticMesh,Property=bCustomizedCollision,Before=Sockets)"));
	GConfig->SetArray(Section, TEXT("Move"), Lines, GEngineIni);
	UE::CookedPropertyOrder::ResetForTest();

	TArray<FProperty*> Order;
	const bool bMoved = UE::CookedPropertyOrder::GetPropertyOrder(UStaticMesh::StaticClass(), /*bSkipEditorOnly*/ true, Order);
	TArray<FProperty*> EditorOrder;
	UE::CookedPropertyOrder::GetPropertyOrder(UStaticMesh::StaticClass(), /*bSkipEditorOnly*/ false, EditorOrder);

	GConfig->SetArray(Section, TEXT("Move"), SavedLines, GEngineIni);
	UE::CookedPropertyOrder::ResetForTest();

	UTEST_TRUE(TEXT("The lines move properties of UStaticMesh"), bMoved);
	TArray<FName> Names;
	for (const FProperty* Property : Order)
	{
		Names.Add(Property->GetFName());
	}
	const int32 Index = Names.IndexOfByKey(FName(TEXT("LightmapUVDensity")));
	UTEST_TRUE(TEXT("LightmapUVDensity is cooked"), Index != INDEX_NONE && Index + 3 < Names.Num());
	UTEST_EQUAL(TEXT("LightMapResolution follows LightmapUVDensity"), Names[Index + 1], FName(TEXT("LightMapResolution")));
	UTEST_EQUAL(TEXT("LightMapCoordinateIndex follows it"), Names[Index + 2], FName(TEXT("LightMapCoordinateIndex")));
	UTEST_EQUAL(TEXT("StaticMeshPaintSupport follows them"), Names[Index + 3], FName(TEXT("StaticMeshPaintSupport")));

	// The unversioned header counts transient properties too, so BodySetup keeps its place as well
	const int32 BodySetupIndex = Names.IndexOfByKey(FName(TEXT("BodySetup")));
	UTEST_TRUE(TEXT("BodySetup is in the order"), BodySetupIndex > 0 && BodySetupIndex + 1 < Names.Num());
	UTEST_EQUAL(TEXT("BodySetup follows DistanceFieldSelfShadowBias"), Names[BodySetupIndex - 1], FName(TEXT("DistanceFieldSelfShadowBias")));
	UTEST_EQUAL(TEXT("LODForCollision follows BodySetup"), Names[BodySetupIndex + 1], FName(TEXT("LODForCollision")));
	// The order lists the class's properties first, then its base classes'
	const int32 NavCollisionIndex = Names.IndexOfByKey(FName(TEXT("NavCollision")));
	UTEST_TRUE(TEXT("NavCollision is in the order"), NavCollisionIndex != INDEX_NONE);
	UTEST_TRUE(TEXT("NavCollision was the last property of UStaticMesh and still is"),
		NavCollisionIndex + 1 == Order.Num() || Order[NavCollisionIndex + 1]->GetOwnerStruct() != UStaticMesh::StaticClass());

	// The order with editor-only properties, which unversioned saves that keep editor data use, has bCustomizedCollision back too
	TArray<FName> EditorNames;
	for (const FProperty* Property : EditorOrder)
	{
		EditorNames.Add(Property->GetFName());
	}
	UTEST_FALSE(TEXT("The game order leaves bCustomizedCollision out"), Names.Contains(FName(TEXT("bCustomizedCollision"))));
	const int32 CustomizedIndex = EditorNames.IndexOfByKey(FName(TEXT("bCustomizedCollision")));
	UTEST_TRUE(TEXT("bCustomizedCollision is in the editor order"), CustomizedIndex > 0 && CustomizedIndex + 1 < EditorNames.Num());
	UTEST_EQUAL(TEXT("bCustomizedCollision follows EditorCameraPosition"), EditorNames[CustomizedIndex - 1], FName(TEXT("EditorCameraPosition")));
	UTEST_EQUAL(TEXT("Sockets follows bCustomizedCollision"), EditorNames[CustomizedIndex + 1], FName(TEXT("Sockets")));
	return true;
}

/**
 * BodySetup and NavCollision were DuplicateTransient as members of UStaticMesh. UHT doesn't allow that specifier on a partial's members,
 * so they are only Transient now. Every way of copying a mesh treats them the same with or without the flag: the test copies a mesh with
 * the flag put back on the two properties, as before the move, and without it, and compares. PIE duplication, DuplicateObject and the
 * transaction buffer use the archive's port flags, and copy in the editor uses FProperty::ShouldPort, all of which check the flag when they
 * run, so setting it here gives the old behavior.
 */
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FStaticMeshEngineDataCopyTest, "Editor.Meshes.StaticMesh.EngineDataCopy", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FStaticMeshEngineDataCopyTest::RunTest(const FString& Parameters)
{
	using namespace UE::Private::StaticMeshEngineDataTest;

	UStaticMesh* Source = CreateBuiltCube();
	if (!Source->GetPartial<FStaticMeshEngineData>().GetNavCollision())
	{
		Source->GetPartial<FStaticMeshEngineData>().SetNavCollision(UNavCollisionBase::ConstructNew(*Source));
	}
	UTEST_NOT_NULL(TEXT("The source has a body setup"), Source->GetPartial<FStaticMeshEngineData>().GetBodySetup());
	UTEST_NOT_NULL(TEXT("The source has a nav collision"), Source->GetPartial<FStaticMeshEngineData>().GetNavCollision());

	FProperty* BodySetup = FindMeshProperty<FProperty>(*this, FStaticMeshEngineData::GetBodySetupName());
	FProperty* NavCollision = FindMeshProperty<FProperty>(*this, TEXT("NavCollision"));
	if (!BodySetup || !NavCollision)
	{
		return false;
	}
	UTEST_FALSE(TEXT("BodySetup is not DuplicateTransient"), BodySetup->HasAnyPropertyFlags(CPF_DuplicateTransient));
	UTEST_FALSE(TEXT("NavCollision is not DuplicateTransient"), NavCollision->HasAnyPropertyFlags(CPF_DuplicateTransient));

	FCopyOutcome Before;
	{
		BodySetup->SetPropertyFlags(CPF_DuplicateTransient);
		NavCollision->SetPropertyFlags(CPF_DuplicateTransient);
		ON_SCOPE_EXIT
		{
			BodySetup->ClearPropertyFlags(CPF_DuplicateTransient);
			NavCollision->ClearPropertyFlags(CPF_DuplicateTransient);
		};
		Before = CopyMesh(Source);
	}
	const FCopyOutcome After = CopyMesh(Source);

	auto TestSame = [this](const TCHAR* What, ESubobjectCopy BeforeValue, ESubobjectCopy AfterValue)
	{
		AddInfo(FString::Printf(TEXT("%s: %s with DuplicateTransient, %s without"), What, LexToString(BeforeValue), LexToString(AfterValue)));
		return TestEqual(*FString::Printf(TEXT("%s is the same with and without DuplicateTransient"), What), (uint8)AfterValue, (uint8)BeforeValue);
	};
	TestSame(TEXT("DuplicateObject, BodySetup"), Before.DuplicateBodySetup, After.DuplicateBodySetup);
	TestSame(TEXT("DuplicateObject, NavCollision"), Before.DuplicateNavCollision, After.DuplicateNavCollision);
	TestSame(TEXT("PIE duplication, BodySetup"), Before.PIEBodySetup, After.PIEBodySetup);
	TestSame(TEXT("PIE duplication, NavCollision"), Before.PIENavCollision, After.PIENavCollision);
	TestSame(TEXT("Duplication in memory, BodySetup"), Before.MemoryDuplicateBodySetup, After.MemoryDuplicateBodySetup);
	TestSame(TEXT("Duplication in memory, NavCollision"), Before.MemoryDuplicateNavCollision, After.MemoryDuplicateNavCollision);
	TestSame(TEXT("Transaction, BodySetup"), Before.TransactionBodySetup, After.TransactionBodySetup);
	TestSame(TEXT("Transaction, NavCollision"), Before.TransactionNavCollision, After.TransactionNavCollision);
	TestEqual(TEXT("Copy text has BodySetup the same with and without DuplicateTransient"), After.bCopyTextHasBodySetup, Before.bCopyTextHasBodySetup);
	TestEqual(TEXT("Copy text has NavCollision the same with and without DuplicateTransient"), After.bCopyTextHasNavCollision, Before.bCopyTextHasNavCollision);

	// Duplicates get their own copies, not the source's
	TestEqual(TEXT("DuplicateObject gives the copy its own body setup"), (uint8)After.DuplicateBodySetup, (uint8)ESubobjectCopy::New);
	TestEqual(TEXT("DuplicateObject gives the copy its own nav collision"), (uint8)After.DuplicateNavCollision, (uint8)ESubobjectCopy::New);
	TestEqual(TEXT("PIE duplication gives the copy its own body setup"), (uint8)After.PIEBodySetup, (uint8)ESubobjectCopy::New);
	TestEqual(TEXT("PIE duplication gives the copy its own nav collision"), (uint8)After.PIENavCollision, (uint8)ESubobjectCopy::New);
	TestFalse(TEXT("Copy text leaves BodySetup out"), After.bCopyTextHasBodySetup);
	TestFalse(TEXT("Copy text leaves NavCollision out"), After.bCopyTextHasNavCollision);
	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
