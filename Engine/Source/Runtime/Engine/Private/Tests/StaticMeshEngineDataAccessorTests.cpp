// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "AI/Navigation/NavCollisionBase.h"
#include "Engine/CollisionProfile.h"
#include "Engine/StaticMesh.h"
#include "Engine/StaticMeshExtension.h"
#include "Misc/AutomationTest.h"
#include "PhysicsEngine/BodySetup.h"
#include "StaticMeshEngineData.h"
#include "UObject/Package.h"
#include "UObject/UObjectIterator.h"

#if WITH_EDITOR
#include "DistanceFieldAtlas.h"
#include "MeshCardBuild.h"
#include "Misc/ScopeExit.h"
#include "StaticMeshDescription.h"
#endif

#if WITH_EDITORONLY_DATA
#include "EditorFramework/AssetImportData.h"
#include "EditorFramework/ThumbnailInfo.h"
#endif

#if WITH_DEV_AUTOMATION_TESTS

#if WITH_EDITOR
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FStaticMeshBuildCancelsReadersTest, "System.Engine.StaticMesh.BuildCancelsReaders",
	EAutomationTestFlags::EngineFilter | EAutomationTestFlags::EditorContext)

bool FStaticMeshBuildCancelsReadersTest::RunTest(const FString& Parameters)
{
	UTEST_NOT_NULL(TEXT("Distance field queue"), GDistanceFieldAsyncQueue);
	UTEST_NOT_NULL(TEXT("Mesh card queue"), GCardRepresentationAsyncQueue);

	UStaticMesh* Mesh = NewObject<UStaticMesh>();
	const FName Slot(TEXT("TestMaterialSlot"));
	Mesh->GetStaticMaterials().Add(FStaticMaterial(nullptr, Slot, Slot));
	UStaticMeshDescription* Cube = UStaticMesh::CreateStaticMeshDescription();
	const FPolygonGroupID Group = Cube->CreatePolygonGroup();
	Cube->SetPolygonGroupMaterialSlotName(Group, Slot);
	FPolygonID Faces[6];
	Cube->CreateCube(FVector::ZeroVector, FVector(50.0), Group, Faces[0], Faces[1], Faces[2], Faces[3], Faces[4], Faces[5]);

	// Both queues defer work while the source has a compilation task. Keep a completed task
	// attached so the readers stay pending until canceled, regardless of worker timing.
	UStaticMesh* Source = NewObject<UStaticMesh>();
	Source->AsyncTask = MakeUnique<FStaticMeshAsyncBuildTask>(Source, TUniquePtr<FStaticMeshBuildContext>());
	Source->AsyncTask->StartSynchronousTask();
	ON_SCOPE_EXIT
	{
		GDistanceFieldAsyncQueue->CancelBuild(Source);
		GCardRepresentationAsyncQueue->CancelBuild(Source);
		Source->AsyncTask.Reset();
	};
	UTEST_TRUE(TEXT("The source keeps readers pending"), Source->IsCompiling());
	FAsyncDistanceFieldTask* DistanceField = new FAsyncDistanceFieldTask();
	DistanceField->StaticMesh = Mesh;
	DistanceField->GenerateSource = Source;
	GDistanceFieldAsyncQueue->AddTask(DistanceField);
	FAsyncCardRepresentationTask* Card = new FAsyncCardRepresentationTask();
	Card->StaticMesh = Mesh;
	Card->GenerateSource = Source;
	Card->GeneratedCardRepresentation = nullptr;
	GCardRepresentationAsyncQueue->AddTask(Card);
	UTEST_EQUAL(TEXT("Distance field queued"), GDistanceFieldAsyncQueue->GetNumOutstandingTasks(Source), 1);
	UTEST_EQUAL(TEXT("Mesh card queued"), GCardRepresentationAsyncQueue->GetNumOutstandingTasks(Source), 1);

	UStaticMesh::FBuildMeshDescriptionsParams Params;
	Params.bMarkPackageDirty = false;
	Params.bFastBuild = true;
	UTEST_TRUE(TEXT("Build from a description"), Mesh->BuildFromMeshDescriptions({ &Cube->GetMeshDescription() }, Params));
	UTEST_EQUAL(TEXT("Distance field reader canceled"), GDistanceFieldAsyncQueue->GetNumOutstandingTasks(Source), 0);
	UTEST_EQUAL(TEXT("Mesh card reader canceled"), GCardRepresentationAsyncQueue->GetNumOutstandingTasks(Source), 0);
	return true;
}
#endif

// Exercise the partial independently of the editor build, which creates these objects before async post load.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FStaticMeshPostLoadWithoutEditorBuildTest, "System.Engine.StaticMesh.PostLoadWithoutEditorBuild",
	EAutomationTestFlags::EngineFilter | EAutomationTestFlags::EditorContext)

bool FStaticMeshPostLoadWithoutEditorBuildTest::RunTest(const FString& Parameters)
{
	UStaticMesh* Mesh = NewObject<UStaticMesh>(GetTransientPackage(), NAME_None, RF_Transient);
	FStaticMeshEngineData& Data = Mesh->GetPartial<FStaticMeshEngineData>();
	UTEST_TRUE(TEXT("A new mesh has navigation data"), (bool)Mesh->bHasNavigationData);
	UTEST_NULL(TEXT("A new mesh has no body setup"), Data.GetBodySetup());
	Data.PostLoad();
	UBodySetup* BodySetup = Data.GetBodySetup();
	UNavCollisionBase* NavCollision = Data.GetNavCollision();
	UTEST_NOT_NULL(TEXT("No editor build: body setup"), BodySetup);
	UTEST_TRUE(TEXT("No editor build: BlockAll profile"), BodySetup->DefaultInstance.GetCollisionProfileName() == UCollisionProfile::BlockAll_ProfileName);
	UTEST_NOT_NULL(TEXT("No editor build: navigation collision"), NavCollision);
	Data.PostLoad();
	UTEST_TRUE(TEXT("Loaded again: the body setup stays"), Data.GetBodySetup() == BodySetup);
	UTEST_TRUE(TEXT("Loaded again: the navigation collision stays"), Data.GetNavCollision() == NavCollision);

	UStaticMesh* NoNavigation = NewObject<UStaticMesh>(GetTransientPackage(), NAME_None, RF_Transient);
	NoNavigation->bHasNavigationData = false;
	FStaticMeshEngineData& WithoutNav = NoNavigation->GetPartial<FStaticMeshEngineData>();
	WithoutNav.PostLoad();
	UTEST_NOT_NULL(TEXT("No navigation data: body setup"), WithoutNav.GetBodySetup());
	UTEST_NULL(TEXT("No navigation data: no navigation collision"), WithoutNav.GetNavCollision());
	return true;
}

// FStaticMeshEngineData and IStaticMeshExtension read and write the same light map settings.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FStaticMeshEngineDataAccessorsTest, "System.Engine.StaticMesh.EngineDataAccessors",
	EAutomationTestFlags::EngineFilter | EAutomationTestFlags_ApplicationContextMask)

bool FStaticMeshEngineDataAccessorsTest::RunTest(const FString& Parameters)
{
	UStaticMesh* Mesh = NewObject<UStaticMesh>(GetTransientPackage(), NAME_None, RF_Transient);
	FStaticMeshEngineData& EngineData = Mesh->GetPartial<FStaticMeshEngineData>();
	IStaticMeshExtension* Extension = Cast<IStaticMeshExtension>(Mesh);
	if (!TestNotNull(TEXT("The mesh has an IStaticMeshExtension"), Extension))
	{
		return false;
	}
	TestEqual(TEXT("The extension is the Engine partial"), static_cast<void*>(Extension), static_cast<void*>(static_cast<IStaticMeshExtension*>(&EngineData)));

	EngineData.SetLightMapResolution(64);
	EngineData.SetLightMapCoordinateIndex(2);
	TestEqual(TEXT("The extension reads the partial's light map resolution"), Extension->GetLightMapResolution(), 64);
	TestEqual(TEXT("The extension reads the partial's light map coordinate index"), Extension->GetLightMapCoordinateIndex(), 2);

	Extension->SetLightMapResolution(128);
	Extension->SetLightMapCoordinateIndex(1);
	TestEqual(TEXT("The partial reads the extension's light map resolution"), EngineData.GetLightMapResolution(), 128);
	TestEqual(TEXT("The partial reads the extension's light map coordinate index"), EngineData.GetLightMapCoordinateIndex(), 1);

	// Callers holding a const mesh read the getters through the const partial.
	const UStaticMesh* ConstMesh = Mesh;
	TestEqual(TEXT("A const mesh reads the light map resolution"), ConstMesh->GetPartial<FStaticMeshEngineData>().GetLightMapResolution(), 128);
	TestEqual(TEXT("A const mesh reads the light map coordinate index"), ConstMesh->GetPartial<FStaticMeshEngineData>().GetLightMapCoordinateIndex(), 1);

	TestEqual(TEXT("Light map resolution name"), FStaticMeshEngineData::GetLightMapResolutionName(), FName(TEXT("LightMapResolution")));
	TestEqual(TEXT("Light map coordinate index name"), FStaticMeshEngineData::GetLightMapCoordinateIndexName(), FName(TEXT("LightMapCoordinateIndex")));
	TestEqual(TEXT("Body setup name"), FStaticMeshEngineData::GetBodySetupName(), FName(TEXT("BodySetup")));

	EngineData.SetBodySetup(nullptr);
	EngineData.CreateBodySetup();
	UBodySetup* BodySetup = EngineData.GetBodySetup();
	if (TestNotNull(TEXT("CreateBodySetup creates a body setup"), BodySetup))
	{
		TestTrue(TEXT("The body setup belongs to the mesh"), BodySetup->GetOuter() == Mesh);
		TestEqual(TEXT("The body setup blocks all"), BodySetup->DefaultInstance.GetCollisionProfileName(), UCollisionProfile::BlockAll_ProfileName);
	}
	EngineData.CreateBodySetup();
	TestTrue(TEXT("CreateBodySetup keeps an existing body setup"), EngineData.GetBodySetup() == BodySetup);

	Mesh->bHasNavigationData = true;
	TestTrue(TEXT("The partial reads the mesh's navigation data"), EngineData.IsNavigationRelevant());

	// UNavCollisionBase is abstract and ConstructNew makes nothing without the navigation system, so the test makes an object of
	// whichever concrete class the target has, and skips the check when it has none.
	UClass* NavCollisionClass = nullptr;
	for (TObjectIterator<UClass> It; It && !NavCollisionClass; ++It)
	{
		if (It->IsChildOf(UNavCollisionBase::StaticClass()) && !It->HasAnyClassFlags(CLASS_Abstract | CLASS_Deprecated | CLASS_NewerVersionExists))
		{
			NavCollisionClass = *It;
		}
	}
	UNavCollisionBase* NavCollision = NavCollisionClass ? NewObject<UNavCollisionBase>(Mesh, NavCollisionClass, NAME_None, RF_Transient) : nullptr;
	if (NavCollision)
	{
		EngineData.SetNavCollision(NavCollision);
		TestTrue(TEXT("SetNavCollision stores the navigation collision"), EngineData.GetNavCollision() == NavCollision);
	}
	else
	{
		AddInfo(TEXT("No concrete navigation collision class: the clearing of an existing navigation collision isn't checked."));
	}

	EngineData.MarkAsNotHavingNavigationData();
	TestFalse(TEXT("MarkAsNotHavingNavigationData clears the navigation flag"), Mesh->bHasNavigationData);
	TestFalse(TEXT("A mesh without navigation data is no longer relevant"), EngineData.IsNavigationRelevant());
	TestNull(TEXT("MarkAsNotHavingNavigationData clears the navigation collision"), EngineData.GetNavCollision());
	EngineData.CreateNavCollision();
	TestNull(TEXT("A mesh without navigation data gets no navigation collision"), EngineData.GetNavCollision());
	if (NavCollision)
	{
		EngineData.SetNavCollision(NavCollision);
		EngineData.RecreateNavCollision();
		TestNull(TEXT("RecreateNavCollision of a mesh without navigation data leaves none"), EngineData.GetNavCollision());
	}

	// A mesh without render data has no LODs, so it lands in none of the lists.
	TArray<FString> MissingUVSets;
	TArray<FString> BadUVSets;
	TArray<FString> ValidUVSets;
	FStaticMeshEngineData::CheckLightMapUVs(Mesh, MissingUVSets, BadUVSets, ValidUVSets, false);
	TestTrue(TEXT("CheckLightMapUVs lists no LOD of a mesh without render data"), MissingUVSets.IsEmpty() && BadUVSets.IsEmpty() && ValidUVSets.IsEmpty());

	const FTransform Offset(FVector(100.0, 0.0, 0.0));
	TestTrue(TEXT("Without navigation collision the bounds are the transformed mesh bounds"), EngineData.GetNavigationBounds(Offset).Equals(Mesh->GetBounds().GetBox().TransformBy(Offset)));

#if WITH_EDITORONLY_DATA
	EngineData.SetCustomizedCollision(true);
	TestTrue(TEXT("Customized collision is set"), EngineData.GetCustomizedCollision());
	EngineData.SetCustomizedCollision(false);
	TestFalse(TEXT("Customized collision is cleared"), EngineData.GetCustomizedCollision());

	UAssetImportData* ImportData = NewObject<UAssetImportData>(Mesh, NAME_None, RF_Transient);
	EngineData.SetAssetImportData(ImportData);
	TestTrue(TEXT("Import data is set"), EngineData.GetAssetImportData() == ImportData);
	EngineData.SetAssetImportData(nullptr);
	TestNull(TEXT("Import data is cleared"), EngineData.GetAssetImportData());

	UThumbnailInfo* ThumbnailInfo = NewObject<UThumbnailInfo>(Mesh, NAME_None, RF_Transient);
	EngineData.SetThumbnailInfo(ThumbnailInfo);
	TestTrue(TEXT("Thumbnail info is set"), EngineData.GetThumbnailInfo() == ThumbnailInfo);
	EngineData.SetThumbnailInfo(nullptr);
	TestNull(TEXT("Thumbnail info is cleared"), EngineData.GetThumbnailInfo());

	TestEqual(TEXT("Import data name"), FStaticMeshEngineData::GetAssetImportDataMemberName(), FName(TEXT("AssetImportData")));
	TestEqual(TEXT("Thumbnail info name"), FStaticMeshEngineData::GetThumbnailInfoMemberName(), FName(TEXT("ThumbnailInfo")));
#endif

	Mesh->MarkAsGarbage();
	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
