// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "AI/Navigation/NavCollisionBase.h"
#include "AI/NavigationSystemBase.h"
#include "Components/StaticMeshComponent.h"
#include "CoreMinimal.h"
#include "DistanceFieldAtlas.h"
#include "EditorFramework/AssetImportData.h"
#include "Engine/CollisionProfile.h"
#include "Engine/StaticMesh.h"
#include "Engine/StaticMeshBuildEditorEvents.h"
#include "Engine/StaticMeshExtension.h"
#include "Engine/StaticMeshRenderResources.h"
#include "HAL/PlatformProcess.h"
#include "Interfaces/ITargetPlatform.h"
#include "Interfaces/ITargetPlatformManagerModule.h"
#include "Interfaces/Interface_CollisionDataProvider.h"
#include "MaterialDomain.h"
#include "Materials/Material.h"
#include "MeshCardBuild.h"
#include "Misc/App.h"
#include "Misc/AutomationTest.h"
#include "Misc/ScopedCVar.h"
#include "Misc/ScopeExit.h"
#include "PhysicsEngine/BodySetup.h"
#include "PhysicsEngine/BoxElem.h"
#include "PreviewScene.h"
#include "RenderingThread.h"
#include "Serialization/ArchiveCountMem.h"
#include "Serialization/ArchiveSavePackageData.h"
#include "Serialization/MemoryReader.h"
#include "Serialization/MemoryWriter.h"
#include "Serialization/ObjectReader.h"
#include "Serialization/ObjectWriter.h"
#include "StaticMeshCompiler.h"
#include "StaticMeshDescription.h"
#include "StaticMeshEditorData.h"
#include "StaticMeshEngineData.h"
#include "StaticMeshEngineRenderData.h"
#include "StaticMeshResources.h"
#include "UObject/ArchiveCookContext.h"
#include "UObject/AssetRegistryTagsContext.h"
#include "UObject/FrameworkObjectVersion.h"
#include "UObject/ObjectSaveContext.h"
#include "UObject/ObjectVersion.h"
#include "UObject/Package.h"
#include "UObject/UnrealType.h"

#if WITH_DEV_AUTOMATION_TESTS

namespace UE::Private::StaticMeshExtensionTest
{

const FName MaterialSlotName(TEXT("TestMaterialSlot"));

// A cube's mesh description, with one polygon group in the test's material slot.
UStaticMeshDescription* CreateCubeDescription(double HalfSize)
{
	UStaticMeshDescription* StaticMeshDescription = UStaticMesh::CreateStaticMeshDescription();
	const FPolygonGroupID PolygonGroupID = StaticMeshDescription->CreatePolygonGroup();
	StaticMeshDescription->SetPolygonGroupMaterialSlotName(PolygonGroupID, MaterialSlotName);
	FPolygonID PolygonIDs[6];
	StaticMeshDescription->CreateCube(FVector::ZeroVector, FVector(HalfSize), PolygonGroupID,
		PolygonIDs[0], PolygonIDs[1], PolygonIDs[2], PolygonIDs[3], PolygonIDs[4], PolygonIDs[5]);
	return StaticMeshDescription;
}

UStaticMesh* CreateMesh()
{
	UStaticMesh* StaticMesh = NewObject<UStaticMesh>(GetTransientPackage(), NAME_None, RF_Transient);
	StaticMesh->GetStaticMaterials().Add(FStaticMaterial(UMaterial::GetDefaultMaterial(MD_Surface), MaterialSlotName, MaterialSlotName));
	return StaticMesh;
}

// A cube built by the editor build, with collision enabled on its section.
UStaticMesh* CreateBuiltCube(double HalfSize)
{
	UStaticMesh* StaticMesh = CreateMesh();
	StaticMesh->GetPartial<FStaticMeshEditorData>().SetNumSourceModels(1);
	*StaticMesh->GetPartial<FStaticMeshEditorData>().CreateMeshDescription(0) = CreateCubeDescription(HalfSize)->GetMeshDescription();
	StaticMesh->GetPartial<FStaticMeshEditorData>().CommitMeshDescription(0);

	UStaticMesh::FBuildParameters BuildParameters;
	BuildParameters.bInSilent = true;
	StaticMesh->Build(BuildParameters);
	FStaticMeshCompilingManager::Get().FinishCompilation({ StaticMesh });
	return StaticMesh;
}

// Builds the mesh from a cube's mesh description by the fast path, which tells the extension.
bool FastBuildCube(UStaticMesh& StaticMesh, bool bBuildSimpleCollision)
{
	UStaticMeshDescription* StaticMeshDescription = CreateCubeDescription(50.0);
	UStaticMesh::FBuildMeshDescriptionsParams Params;
	Params.bMarkPackageDirty = false;
	Params.bBuildSimpleCollision = bBuildSimpleCollision;
	Params.bFastBuild = true;
	// Physics cooks the collision from the render data's triangles, which it can read only with CPU access
	Params.bAllowCpuAccess = true;
	return StaticMesh.BuildFromMeshDescriptions({ &StaticMeshDescription->GetMeshDescription() }, Params);
}

// A component that uses the mesh in a preview scene, with physics state when the mesh has a body setup.
struct FMeshInPreviewScene
{
	FPreviewScene PreviewScene{ FPreviewScene::ConstructionValues() };
	UStaticMeshComponent* Component = nullptr;

	explicit FMeshInPreviewScene(UStaticMesh* StaticMesh)
	{
		Component = NewObject<UStaticMeshComponent>(GetTransientPackage(), NAME_None, RF_Transient);
		Component->SetStaticMesh(StaticMesh);
		PreviewScene.AddComponent(Component, FTransform::Identity);
		PreviewScene.GetWorld()->SendAllEndOfFrameUpdates();
		FlushRenderingCommands();
	}
};

// Waits for the distance field and mesh card builds that read the mesh's render data, so it can be replaced.
void FinishDistanceFieldAndMeshCardWork(UStaticMesh* StaticMesh)
{
	if (GDistanceFieldAsyncQueue)
	{
		GDistanceFieldAsyncQueue->BlockUntilBuildComplete(StaticMesh, /*bWarnIfBlocked*/ false);
	}
	if (GCardRepresentationAsyncQueue)
	{
		GCardRepresentationAsyncQueue->BlockUntilBuildComplete(StaticMesh, /*bWarnIfBlocked*/ false);
	}
}

// The triangle data the mesh gives physics.
FTriMeshCollisionData GetTriMeshData(UStaticMesh& StaticMesh)
{
	FTriMeshCollisionData CollisionData;
	StaticMesh.GetPartial<FStaticMeshEngineData>().GetPhysicsTriMeshData(&CollisionData, /*bInUseAllTriData*/ true);
	return CollisionData;
}

// Whether the mesh gives physics the triangles of Expected: the same vertices, triangles and material indices.
bool GivesTriMesh(UStaticMesh& StaticMesh, const FTriMeshCollisionData& Expected)
{
	const FTriMeshCollisionData Actual = GetTriMeshData(StaticMesh);
	return Actual.Vertices == Expected.Vertices
		&& Actual.Indices.Num() == Expected.Indices.Num()
		&& FMemory::Memcmp(Actual.Indices.GetData(), Expected.Indices.GetData(), Actual.Indices.Num() * sizeof(FTriIndices)) == 0
		&& Actual.MaterialIndices == Expected.MaterialIndices;
}

} // namespace UE::Private::StaticMeshExtensionTest

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FStaticMeshExtensionDuplicateTest, "Editor.Meshes.StaticMesh.Extension.Duplicate", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FStaticMeshExtensionDuplicateTest::RunTest(const FString& Parameters)
{
	using namespace UE::Private::StaticMeshExtensionTest;

	UStaticMesh* Mesh = CreateBuiltCube(50.0);
	UStaticMesh* Copy = DuplicateObject<UStaticMesh>(Mesh, GetTransientPackage());
	UTEST_NOT_NULL(TEXT("Duplicate mesh"), Copy);
	FStaticMeshCompilingManager::Get().FinishCompilation({ Copy });
	UAssetImportData* CopyData = Copy->GetPartial<FStaticMeshEngineData>().GetAssetImportData();
	UTEST_NOT_NULL(TEXT("Duplicate has import data"), CopyData);
	TestTrue(TEXT("Duplicate owns a distinct import object"), CopyData != Mesh->GetPartial<FStaticMeshEngineData>().GetAssetImportData() && CopyData->GetOuter() == Copy);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FStaticMeshExtensionRebuildTest, "Editor.Meshes.StaticMesh.Extension.Rebuild", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FStaticMeshExtensionRebuildTest::RunTest(const FString& Parameters)
{
	using namespace UE::Private::StaticMeshExtensionTest;

	if (!FApp::CanEverRender())
	{
		AddInfo(TEXT("Render-state recreation requires a rendering editor."));
		return true;
	}

	UStaticMesh* Mesh = CreateMesh();
	UTEST_TRUE(TEXT("Initial build"), FastBuildCube(*Mesh, /*bBuildSimpleCollision*/ true));
	FMeshInPreviewScene Scene(Mesh);
	UTEST_TRUE(TEXT("The mesh has render resources"), Mesh->AreRenderingResourcesInitialized());
	UTEST_TRUE(TEXT("The component starts with render state"), Scene.Component->IsRenderStateCreated());
	for (int32 BuildIndex = 0; BuildIndex < 2; ++BuildIndex)
	{
		UTEST_TRUE(TEXT("Rebuild with a component using the mesh"), FastBuildCube(*Mesh, /*bBuildSimpleCollision*/ true));
		UTEST_TRUE(TEXT("The component has render state after rebuilding"), Scene.Component->IsRenderStateCreated());
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FStaticMeshExtensionUVTest, "Editor.Meshes.StaticMesh.Extension.UVChannelData", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FStaticMeshExtensionUVTest::RunTest(const FString& Parameters)
{
	using namespace UE::Private::StaticMeshExtensionTest;

	UStaticMesh* Mesh = CreateBuiltCube(50.0);
	UTEST_NOT_NULL(TEXT("Render data"), Mesh->GetRenderData());
	UTEST_TRUE(TEXT("LOD 0"), Mesh->GetRenderData()->LODResources.Num() > 0);
	FStaticMeshLODResources& LOD = Mesh->GetRenderData()->LODResources[0];
	UTEST_TRUE(TEXT("UV channel 0"), LOD.GetNumTexCoords() > 0);
	UTEST_EQUAL(TEXT("One section before splitting the sample"), LOD.Sections.Num(), 1);
	FinishDistanceFieldAndMeshCardWork(Mesh);
	Mesh->ReleaseResources();
	FlushRenderingCommands();
	const FStaticMeshSection OriginalSection = LOD.Sections[0];
	LOD.Sections.Add(OriginalSection);
	LOD.Sections[0].UVDensities[0] = 6.0f;
	LOD.Sections[0].Weights[0] = 1.0f;
	LOD.Sections[1].UVDensities[0] = 14.0f;
	LOD.Sections[1].Weights[0] = 3.0f;
	FStaticMeshEngineData& EngineData = Mesh->GetPartial<FStaticMeshEngineData>();
	EngineData.SetLightMapCoordinateIndex(0);
	Mesh->UpdateUVChannelData(true);
	TestEqual(TEXT("Light map uses the selected channel's weighted density"), Mesh->GetLightmapUVDensity(), 12.0f);
	EngineData.SetLightMapCoordinateIndex(LOD.GetNumTexCoords());
	Mesh->UpdateUVChannelData(true);
	TestEqual(TEXT("A missing light map channel clears the old density"), Mesh->GetLightmapUVDensity(), 0.0f);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FStaticMeshCompilingTagsTest, "Editor.Meshes.StaticMesh.Extension.CompilingTags", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FStaticMeshCompilingTagsTest::RunTest(const FString& Parameters)
{
	using namespace UE::Private::StaticMeshExtensionTest;

	if (!FPlatformProcess::SupportsMultithreading())
	{
		AddInfo(TEXT("Async mesh compilation requires multithreading."));
		return true;
	}

	UStaticMesh* StaticMesh = CreateMesh();
	StaticMesh->GetPartial<FStaticMeshEditorData>().SetNumSourceModels(1);
	*StaticMesh->GetPartial<FStaticMeshEditorData>().CreateMeshDescription(0) = CreateCubeDescription(50.0)->GetMeshDescription();
	StaticMesh->GetPartial<FStaticMeshEditorData>().CommitMeshDescription(0);

	FScopedCVar<int32> AsyncCompilation(TEXT("Editor.AsyncStaticMeshCompilation"), 1, TEXT("StaticMeshCompilingTagsTest"));
	ON_SCOPE_EXIT
	{
		FStaticMeshCompilingManager::Get().FinishCompilation({ StaticMesh });
	};

	UStaticMesh::FBuildParameters BuildParameters;
	BuildParameters.bInSilent = true;
	StaticMesh->Build(BuildParameters);
	UTEST_TRUE(TEXT("Build started asynchronously"), StaticMesh->IsCompiling());

	FAssetRegistryTagsContextData TagsData(StaticMesh);
	FAssetRegistryTagsContext Tags(TagsData);
	StaticMesh->GetAssetRegistryTags(Tags);
	TestTrue(TEXT("SourceFile is present during compilation"), Tags.ContainsTag(UObject::SourceFileTagName()));
	TestTrue(TEXT("Requesting tags did not finish compilation"), StaticMesh->IsCompiling());
	return true;
}

/**
 * Every static mesh has an IStaticMeshExtension, which Engine implements in a partial of UStaticMesh. Its Asset data is the body setup and
 * navigation collision references, which UStaticMesh::Serialize writes before the lighting guid: the mesh's stream starts with what the
 * extension writes, at the place Editor.Meshes.StaticMesh.EngineDataSerialize pins.
 */
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FStaticMeshExtensionSerializeTest, "Editor.Meshes.StaticMesh.Extension.Serialize", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FStaticMeshExtensionSerializeTest::RunTest(const FString& Parameters)
{
	using namespace UE::Private::StaticMeshExtensionTest;

	UStaticMesh* StaticMesh = CreateMesh();
	IStaticMeshExtension* Extension = Cast<IStaticMeshExtension>(StaticMesh);
	UTEST_NOT_NULL(TEXT("The mesh has an extension"), Extension);
	UTEST_TRUE(TEXT("The mesh implements the extension interface"), StaticMesh->GetClass()->ImplementsInterface(UStaticMeshExtension::StaticClass()));

	UBodySetup* BodySetup = NewObject<UBodySetup>(StaticMesh);
	StaticMesh->GetPartial<FStaticMeshEngineData>().SetBodySetup(BodySetup);
	UNavCollisionBase* NavCollision = UNavCollisionBase::ConstructNew(*StaticMesh);
	UTEST_NOT_NULL(TEXT("Navigation collision"), NavCollision);
	StaticMesh->GetPartial<FStaticMeshEngineData>().SetNavCollision(NavCollision);
	StaticMesh->SetLightingGuid(FGuid(1, 2, 3, 4));

	// The extension writes the two references
	TArray<uint8> ExtensionBytes;
	{
		FObjectWriter Writer(ExtensionBytes);
		Extension->SerializeExtension(Writer, EStaticMeshSerializePoint::Asset);
	}
	TArray<uint8> ReferenceBytes;
	{
		FObjectWriter Writer(ReferenceBytes);
		UBodySetup* LocalBodySetup = BodySetup;
		UNavCollisionBase* LocalNavCollision = NavCollision;
		Writer << LocalBodySetup << LocalNavCollision;
	}
	UTEST_TRUE(TEXT("Asset: the body setup and navigation collision references"), ExtensionBytes == ReferenceBytes);

	// ... and the mesh writes them right before its lighting guid
	TArray<uint8> MeshBytes;
	{
		FObjectWriter Writer(MeshBytes);
		StaticMesh->Serialize(Writer);
	}
	TArray<uint8> GuidBytes;
	{
		FObjectWriter Writer(GuidBytes);
		FGuid LightingGuid = StaticMesh->GetLightingGuid();
		Writer << LightingGuid;
	}
	TArray<uint8> ExtensionThenGuid = ExtensionBytes;
	ExtensionThenGuid.Append(GuidBytes);
	bool bFound = false;
	for (int32 Offset = 0; Offset + ExtensionThenGuid.Num() <= MeshBytes.Num(); ++Offset)
	{
		if (FMemory::Memcmp(MeshBytes.GetData() + Offset, ExtensionThenGuid.GetData(), ExtensionThenGuid.Num()) == 0)
		{
			bFound = true;
			break;
		}
	}
	UTEST_TRUE(TEXT("The mesh's stream has the extension's data followed by the lighting guid"), bFound);

	// Loading takes the references back
	UStaticMesh* Loaded = CreateMesh();
	FObjectReader Reader(ExtensionBytes);
	Cast<IStaticMeshExtension>(Loaded)->SerializeExtension(Reader, EStaticMeshSerializePoint::Asset);
	UTEST_TRUE(TEXT("Load: the whole data is read"), Reader.AtEnd());
	UTEST_TRUE(TEXT("Load: the body setup"), Loaded->GetPartial<FStaticMeshEngineData>().GetBodySetup() == BodySetup);
	UTEST_TRUE(TEXT("Load: the navigation collision"), Loaded->GetPartial<FStaticMeshEngineData>().GetNavCollision() == NavCollision);

	// Counting memory counts the two objects too
	{
		FArchiveCountMem ReferencesCount(nullptr);
		UBodySetup* LocalBodySetup = BodySetup;
		UNavCollisionBase* LocalNavCollision = NavCollision;
		ReferencesCount << LocalBodySetup << LocalNavCollision;
		FArchiveCountMem ExpectedCount(nullptr);
		ExpectedCount << LocalBodySetup << LocalNavCollision;
		BodySetup->Serialize(ExpectedCount);
		NavCollision->Serialize(ExpectedCount);
		FArchiveCountMem Count(nullptr);
		Extension->SerializeExtension(Count, EStaticMeshSerializePoint::Asset);
		UTEST_EQUAL(TEXT("Counting memory: the references and the two objects"), Count.GetNum(), ExpectedCount.GetNum());
		UTEST_TRUE(TEXT("Counting memory: more than the references"), Count.GetNum() > ReferencesCount.GetNum());
	}

	// The light map settings are the extension's data, with their defaults
	UTEST_EQUAL(TEXT("A new mesh's light map resolution"), CreateMesh()->GetPartial<FStaticMeshEngineData>().GetLightMapResolution(), 4);
	UTEST_EQUAL(TEXT("A new mesh's light map coordinate index"), CreateMesh()->GetPartial<FStaticMeshEngineData>().GetLightMapCoordinateIndex(), 0);
	return true;
}

/**
 * The extension fixes up the collision of old data when it loads its Asset data: a body setup loaded from a stream older than
 * UseBodySetupCollisionProfile gets the BlockAll profile, a newer one keeps its own, and a stream older than the navigation collision
 * reference reads only the body setup and leaves the mesh's navigation collision as it is.
 */
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FStaticMeshExtensionCollisionProfileFixupTest, "Editor.Meshes.StaticMesh.Extension.CollisionProfileFixup", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FStaticMeshExtensionCollisionProfileFixupTest::RunTest(const FString& Parameters)
{
	using namespace UE::Private::StaticMeshExtensionTest;

	// The object references, as an FObjectReader reads them
	auto WriteReferences = [](std::initializer_list<UObject*> Objects)
	{
		TArray<uint8> Bytes;
		FObjectWriter Writer(Bytes);
		for (UObject* Object : Objects)
		{
			Writer << Object;
		}
		return Bytes;
	};

	for (const bool bOld : { true, false })
	{
		UStaticMesh* StaticMesh = CreateMesh();
		UBodySetup* BodySetup = NewObject<UBodySetup>(StaticMesh);
		BodySetup->DefaultInstance.SetCollisionProfileName(TEXT("NoCollision"));

		TArray<uint8> Bytes = WriteReferences({ BodySetup, nullptr });
		FObjectReader Reader(Bytes);
		Reader.SetCustomVersion(FFrameworkObjectVersion::GUID, bOld ? FFrameworkObjectVersion::UseBodySetupCollisionProfile - 1 : FFrameworkObjectVersion::LatestVersion, TEXT("FrameworkObjectVersion"));
		Cast<IStaticMeshExtension>(StaticMesh)->SerializeExtension(Reader, EStaticMeshSerializePoint::Asset);

		UTEST_TRUE(TEXT("The whole data is read"), Reader.AtEnd());
		UTEST_TRUE(TEXT("The body setup is set"), StaticMesh->GetPartial<FStaticMeshEngineData>().GetBodySetup() == BodySetup);
		UTEST_TRUE(bOld ? TEXT("Old data gets BlockAll") : TEXT("New data keeps its profile"), BodySetup->DefaultInstance.GetCollisionProfileName() ==
			(bOld ? UCollisionProfile::BlockAll_ProfileName : FName(TEXT("NoCollision"))));
	}

	{
		UStaticMesh* StaticMesh = CreateMesh();
		UBodySetup* BodySetup = NewObject<UBodySetup>(StaticMesh);
		UNavCollisionBase* NavCollision = UNavCollisionBase::ConstructNew(*StaticMesh);
		UTEST_NOT_NULL(TEXT("Navigation collision"), NavCollision);
		StaticMesh->GetPartial<FStaticMeshEngineData>().SetNavCollision(NavCollision);

		TArray<uint8> Bytes = WriteReferences({ BodySetup });
		FObjectReader Reader(Bytes);
		Reader.SetUEVer(FPackageFileVersion::CreateUE4Version(EUnrealEngineObjectUE4Version(VER_UE4_STATIC_MESH_STORE_NAV_COLLISION - 1)));
		Cast<IStaticMeshExtension>(StaticMesh)->SerializeExtension(Reader, EStaticMeshSerializePoint::Asset);
		UTEST_TRUE(TEXT("Old stream: only the body setup is read"), Reader.AtEnd());
		UTEST_TRUE(TEXT("Old stream: the body setup is set"), StaticMesh->GetPartial<FStaticMeshEngineData>().GetBodySetup() == BodySetup);
		UTEST_TRUE(TEXT("Old stream: the navigation collision stays"), StaticMesh->GetPartial<FStaticMeshEngineData>().GetNavCollision() == NavCollision);
	}
	return true;
}

/**
 * The navigation members Engine defines: CreateNavCollision creates the navigation collision of a mesh with navigation data and a body
 * setup, RecreateNavCollision replaces it, GetNavigationBounds are its bounds when valid, MarkAsNotHavingNavigationData drops it, and
 * BroadcastNavCollisionChange updates the navigation relevance of the components that use the mesh when the navigation system wants to know.
 */
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FStaticMeshExtensionNavCollisionTest, "Editor.Meshes.StaticMesh.Extension.NavCollision", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FStaticMeshExtensionNavCollisionTest::RunTest(const FString& Parameters)
{
	using namespace UE::Private::StaticMeshExtensionTest;

	UStaticMesh* StaticMesh = CreateBuiltCube(50.0);
	UTEST_TRUE(TEXT("The mesh has navigation data"), (bool)StaticMesh->bHasNavigationData);
	UTEST_NOT_NULL(TEXT("The mesh has a body setup"), StaticMesh->GetPartial<FStaticMeshEngineData>().GetBodySetup());

	StaticMesh->GetPartial<FStaticMeshEngineData>().SetNavCollision(nullptr);
	StaticMesh->GetPartial<FStaticMeshEngineData>().CreateNavCollision();
	UNavCollisionBase* NavCollision = StaticMesh->GetPartial<FStaticMeshEngineData>().GetNavCollision();
	UTEST_NOT_NULL(TEXT("CreateNavCollision: navigation collision"), NavCollision);

	const FBox NavCollisionBounds = NavCollision->GetBounds();
	const FBox ExpectedBounds = NavCollisionBounds.IsValid ? NavCollisionBounds : StaticMesh->GetBounds().GetBox();
	const FTransform LocalToWorld(FVector(10.0, 20.0, 30.0));
	UTEST_TRUE(TEXT("GetNavigationBounds: the navigation collision's bounds"), StaticMesh->GetPartial<FStaticMeshEngineData>().GetNavigationBounds(LocalToWorld).Equals(ExpectedBounds.TransformBy(LocalToWorld)));

	StaticMesh->GetPartial<FStaticMeshEngineData>().RecreateNavCollision();
	UTEST_NOT_NULL(TEXT("RecreateNavCollision: navigation collision"), StaticMesh->GetPartial<FStaticMeshEngineData>().GetNavCollision());
	UTEST_TRUE(TEXT("RecreateNavCollision: a new one"), StaticMesh->GetPartial<FStaticMeshEngineData>().GetNavCollision() != NavCollision);

	{
		FMeshInPreviewScene Scene(StaticMesh);
		StaticMesh->GetPartial<FStaticMeshEngineData>().MarkAsNotHavingNavigationData();
		UTEST_FALSE(TEXT("MarkAsNotHavingNavigationData: no navigation data"), (bool)StaticMesh->bHasNavigationData);
		UTEST_NULL(TEXT("MarkAsNotHavingNavigationData: no navigation collision"), StaticMesh->GetPartial<FStaticMeshEngineData>().GetNavCollision());

		Scene.Component->bNavigationRelevant = !Scene.Component->IsNavigationRelevant();
		StaticMesh->GetPartial<FStaticMeshEngineData>().BroadcastNavCollisionChange();
		if (FNavigationSystem::WantsComponentChangeNotifies())
		{
			UTEST_EQUAL(TEXT("BroadcastNavCollisionChange: the component's relevance is updated"), (bool)Scene.Component->bNavigationRelevant, Scene.Component->IsNavigationRelevant());
		}
		else
		{
			UTEST_NOT_EQUAL(TEXT("BroadcastNavCollisionChange: nothing changes when the navigation system doesn't want to know"), (bool)Scene.Component->bNavigationRelevant, Scene.Component->IsNavigationRelevant());
		}
	}

	StaticMesh->GetPartial<FStaticMeshEngineData>().CreateNavCollision();
	UTEST_NULL(TEXT("CreateNavCollision: none without navigation data"), StaticMesh->GetPartial<FStaticMeshEngineData>().GetNavCollision());
	return true;
}

/**
 * Editor post load creates the collision objects before the async step that reads them.
 * System.Engine.StaticMesh.PostLoadWithoutEditorBuild covers the game path in Engine.
 */
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FStaticMeshExtensionPostLoadTest, "Editor.Meshes.StaticMesh.Extension.PostLoad", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FStaticMeshExtensionPostLoadTest::RunTest(const FString& Parameters)
{
	using namespace UE::Private::StaticMeshExtensionTest;

	// With the editor build, which reads them in its async step: its first step creates them
	{
		UStaticMesh* StaticMesh = CreateBuiltCube(50.0);
		StaticMesh->GetPartial<FStaticMeshEngineData>().SetBodySetup(nullptr);
		StaticMesh->GetPartial<FStaticMeshEngineData>().SetNavCollision(nullptr);
		// The post load builds the mesh again, which the distance field and card builds of the first build may still be reading
		FinishDistanceFieldAndMeshCardWork(StaticMesh);
		// UStaticMesh::PostLoad alone, without the partial post loads that ConditionalPostLoad runs after it: the objects must exist when
		// it returns, before its async step runs.
		StaticMesh->PostLoad();
		const bool bHasBodySetup = StaticMesh->GetPartial<FStaticMeshEngineData>().GetBodySetup() != nullptr;
		const bool bHasNavCollision = StaticMesh->GetPartial<FStaticMeshEngineData>().GetNavCollision() != nullptr;
		FStaticMeshCompilingManager::Get().FinishCompilation({ StaticMesh });
		UTEST_TRUE(TEXT("PostLoad: body setup before the async step"), bHasBodySetup);
		UTEST_TRUE(TEXT("PostLoad: navigation collision before the async step"), bHasNavCollision);

		StaticMesh->GetPartial<FStaticMeshEngineData>().SetBodySetup(nullptr);
		StaticMesh->GetPartial<FStaticMeshEngineData>().SetNavCollision(nullptr);
		FinishDistanceFieldAndMeshCardWork(StaticMesh);
		StaticMesh->SetFlags(RF_NeedPostLoad);
		StaticMesh->ConditionalPostLoad();
		if (FStaticMeshCompilingManager::Get().IsAsyncStaticMeshCompilationEnabled())
		{
			// The partial post loads that follow UStaticMesh::PostLoad leave the async step running: reading the objects would wait for it
			UTEST_TRUE(TEXT("ConditionalPostLoad: the async step is still running"), StaticMesh->IsCompiling());
		}
		else
		{
			AddInfo(TEXT("Async static mesh compilation is off: the post load has no async step to leave running."));
		}
		FStaticMeshCompilingManager::Get().FinishCompilation({ StaticMesh });
		UTEST_NOT_NULL(TEXT("ConditionalPostLoad: body setup"), StaticMesh->GetPartial<FStaticMeshEngineData>().GetBodySetup());
		UTEST_NOT_NULL(TEXT("ConditionalPostLoad: navigation collision"), StaticMesh->GetPartial<FStaticMeshEngineData>().GetNavCollision());
	}
	return true;
}

/**
 * The build from mesh descriptions tells the extension. After the fast path it gives the mesh a fresh body setup with one box around the
 * render bounds when asked for simple collision; after UStaticMesh::Build it keeps the body setup. For a mesh that had render resources it
 * recreates the physics state of the components that use the mesh.
 */
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FStaticMeshExtensionBuildTest, "Editor.Meshes.StaticMesh.Extension.Build", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FStaticMeshExtensionBuildTest::RunTest(const FString& Parameters)
{
	using namespace UE::Private::StaticMeshExtensionTest;

	for (const bool bBuildSimpleCollision : { false, true })
	{
		UStaticMesh* StaticMesh = CreateMesh();
		UTEST_TRUE(TEXT("The mesh builds"), FastBuildCube(*StaticMesh, bBuildSimpleCollision));
		UBodySetup* BodySetup = StaticMesh->GetPartial<FStaticMeshEngineData>().GetBodySetup();
		UTEST_NOT_NULL(TEXT("Body setup"), BodySetup);
		UTEST_TRUE(TEXT("BlockAll profile"), BodySetup->DefaultInstance.GetCollisionProfileName() == UCollisionProfile::BlockAll_ProfileName);
		UTEST_EQUAL(TEXT("Boxes"), BodySetup->AggGeom.BoxElems.Num(), bBuildSimpleCollision ? 1 : 0);
		if (bBuildSimpleCollision)
		{
			const FBoxSphereBounds& Bounds = StaticMesh->GetRenderData()->Bounds;
			const FKBoxElem& Box = BodySetup->AggGeom.BoxElems[0];
			UTEST_EQUAL(TEXT("The box is centered on the bounds"), Box.Center, Bounds.Origin);
			UTEST_EQUAL(TEXT("The box has the size of the bounds"), FVector(Box.X, Box.Y, Box.Z), Bounds.BoxExtent * 2.0);
		}
	}

	// A component with physics state gets it recreated, only when the mesh had render resources
	UStaticMesh* StaticMesh = CreateMesh();
	UTEST_TRUE(TEXT("The mesh builds"), FastBuildCube(*StaticMesh, /*bBuildSimpleCollision*/ true));
	FMeshInPreviewScene Scene(StaticMesh);
	if (!Scene.Component->IsPhysicsStateCreated())
	{
		AddInfo(TEXT("The component has no physics state: its recreation isn't checked."));
		return true;
	}
	// A box far from the mesh, which the component's body has only once its physics state is created again
	const FVector FarCenter(1000.0, 0.0, 0.0);
	FKBoxElem FarBox(10.0);
	FarBox.Center = FarCenter;
	StaticMesh->GetPartial<FStaticMeshEngineData>().GetBodySetup()->AggGeom.BoxElems.Add(FarBox);
	StaticMesh->GetPartial<FStaticMeshEngineData>().GetBodySetup()->CreatePhysicsMeshes();
	auto BodyHasFarBox = [&Scene, &FarCenter]()
	{
		return Scene.Component->IsPhysicsStateCreated() && Scene.Component->GetBodyInstance()->GetBodyBounds().IsInside(FarCenter);
	};
	UTEST_FALSE(TEXT("Before: the body doesn't have the far box"), BodyHasFarBox());

	// A build by UStaticMesh::Build keeps the body setup and its boxes
	IStaticMeshExtension* Extension = Cast<IStaticMeshExtension>(StaticMesh);
	const UStaticMesh::FBuildMeshDescriptionsParams BuildParams;
	UBodySetup* BuiltBodySetup = StaticMesh->GetPartial<FStaticMeshEngineData>().GetBodySetup();
	Extension->OnBuiltFromMeshDescriptions(BuildParams, /*bHadRenderResources*/ false);
	UTEST_FALSE(TEXT("A new mesh: the physics state stays"), BodyHasFarBox());
	UTEST_TRUE(TEXT("Built by Build: the body setup stays"), StaticMesh->GetPartial<FStaticMeshEngineData>().GetBodySetup() == BuiltBodySetup);
	Extension->OnBuiltFromMeshDescriptions(BuildParams, /*bHadRenderResources*/ true);
	UTEST_TRUE(TEXT("A rendered mesh: the physics state is created again, with the far box"), BodyHasFarBox());

	// A rebuild through BuildFromMeshDescriptions does the same for a mesh whose render resources are initialized. The rebuild keeps the
	// body setup and its boxes.
	if (!StaticMesh->AreRenderingResourcesInitialized())
	{
		AddInfo(TEXT("The mesh's rendering resources aren't initialized (no RHI): the rebuild isn't checked."));
		return true;
	}
	FarBox.Center = FVector(0.0, 1000.0, 0.0);
	StaticMesh->GetPartial<FStaticMeshEngineData>().GetBodySetup()->AggGeom.BoxElems.Add(FarBox);
	StaticMesh->GetPartial<FStaticMeshEngineData>().GetBodySetup()->CreatePhysicsMeshes();
	const FVector SecondFarCenter = FarBox.Center;
	auto BodyHasSecondFarBox = [&Scene, &SecondFarCenter]()
	{
		return Scene.Component->IsPhysicsStateCreated() && Scene.Component->GetBodyInstance()->GetBodyBounds().IsInside(SecondFarCenter);
	};
	UTEST_FALSE(TEXT("Before the rebuild: the body doesn't have the second far box"), BodyHasSecondFarBox());
	FinishDistanceFieldAndMeshCardWork(StaticMesh);
	UTEST_TRUE(TEXT("The mesh rebuilds"), FastBuildCube(*StaticMesh, /*bBuildSimpleCollision*/ false));
	UTEST_TRUE(TEXT("Rebuilt: the physics state is created again, with the second far box"), BodyHasSecondFarBox());
	return true;
}

/**
 * A change of the static materials, which SetMaterial makes, rebuilds the physics meshes of the body setup: a material change can change
 * which sections collide.
 */
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FStaticMeshExtensionMaterialChangedTest, "Editor.Meshes.StaticMesh.Extension.MaterialChanged", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FStaticMeshExtensionMaterialChangedTest::RunTest(const FString& Parameters)
{
	using namespace UE::Private::StaticMeshExtensionTest;

	UStaticMesh* StaticMesh = CreateBuiltCube(50.0);
	UBodySetup* BodySetup = StaticMesh->GetPartial<FStaticMeshEngineData>().GetBodySetup();
	UTEST_NOT_NULL(TEXT("Body setup"), BodySetup);

	BodySetup->InvalidatePhysicsData();
	UTEST_FALSE(TEXT("Invalidated: no physics meshes"), BodySetup->bCreatedPhysicsMeshes);
	// SetMaterial can build the mesh again, which the distance field and card builds of the first build may still be reading
	FinishDistanceFieldAndMeshCardWork(StaticMesh);
	StaticMesh->SetMaterial(0, UMaterial::GetDefaultMaterial(MD_Surface));
	FStaticMeshCompilingManager::Get().FinishCompilation({ StaticMesh });
	UTEST_TRUE(TEXT("SetMaterial: the physics meshes are created"), BodySetup->bCreatedPhysicsMeshes);

	// A material change on a mesh with no source model to build: the body setup rebuilds its physics meshes all the same
	FProperty* StaticMaterialsProperty = UStaticMesh::StaticClass()->FindPropertyByName(UStaticMesh::GetStaticMaterialsName());
	UTEST_NOT_NULL(TEXT("The static materials property"), StaticMaterialsProperty);
	{
		UStaticMesh* Unbuilt = CreateMesh();
		UBodySetup* UnbuiltBodySetup = NewObject<UBodySetup>(Unbuilt);
		Unbuilt->GetPartial<FStaticMeshEngineData>().SetBodySetup(UnbuiltBodySetup);
		UnbuiltBodySetup->InvalidatePhysicsData();
		FPropertyChangedEvent Event(StaticMaterialsProperty);
		Unbuilt->PostEditChangeProperty(Event);
		UTEST_TRUE(TEXT("Static materials changed: the physics meshes are created"), UnbuiltBodySetup->bCreatedPhysicsMeshes);
	}

	// A mesh without a body setup has nothing to rebuild
	UStaticMesh* NoBodySetup = CreateMesh();
	FPropertyChangedEvent Event(StaticMaterialsProperty);
	NoBodySetup->PostEditChangeProperty(Event);
	UTEST_NULL(TEXT("No body setup: none is created"), NoBodySetup->GetPartial<FStaticMeshEngineData>().GetBodySetup());
	return true;
}

/**
 * The collision data a cooked cooker keeps with the cooked render data is the extension's CookedPlatformData: what one mesh saves, another
 * loads and then gives physics instead of its own triangles, until the render data is replaced. A stream cooked for a platform that strips
 * the data needed for cooking has none, and loads to its end; a whole mesh loaded from such a stream drops the data it kept.
 */
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FStaticMeshExtensionCookedCookerCollisionTest, "Editor.Meshes.StaticMesh.Extension.CookedCookerCollision", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FStaticMeshExtensionCookedCookerCollisionTest::RunTest(const FString& Parameters)
{
	using namespace UE::Private::StaticMeshExtensionTest;

	UStaticMesh* Saved = CreateBuiltCube(50.0);
	UStaticMesh* Loading = CreateBuiltCube(100.0);
	const FTriMeshCollisionData SavedData = GetTriMeshData(*Saved);
	UTEST_TRUE(TEXT("The saved mesh has triangles"), SavedData.Vertices.Num() > 0);
	UTEST_FALSE(TEXT("The meshes have different triangles"), GetTriMeshData(*Loading).Vertices == SavedData.Vertices);

	TArray<uint8> Bytes;
	FMemoryWriter Writer(Bytes);
	Cast<IStaticMeshExtension>(Saved)->SerializeExtension(Writer, EStaticMeshSerializePoint::CookedPlatformData);
	IStaticMeshExtension* LoadingExtension = Cast<IStaticMeshExtension>(Loading);
	{
		FMemoryReader Reader(Bytes);
		LoadingExtension->SerializeExtension(Reader, EStaticMeshSerializePoint::CookedPlatformData);
		UTEST_TRUE(TEXT("The whole collision data is read"), Reader.AtEnd());
	}
	UTEST_TRUE(TEXT("The loading mesh gives the loaded triangles"), GivesTriMesh(*Loading, SavedData));

	LoadingExtension->OnRenderDataReplaced();
	UTEST_FALSE(TEXT("OnRenderDataReplaced: the mesh gives its own triangles"), GivesTriMesh(*Loading, SavedData));

	// SetRenderData drops the data with the render data it describes. With render data that has no LODs, the mesh has triangles only
	// while it keeps the loaded data.
	{
		FMemoryReader Reader(Bytes);
		LoadingExtension->SerializeExtension(Reader, EStaticMeshSerializePoint::CookedPlatformData);
		UTEST_TRUE(TEXT("Loaded again: the mesh gives the loaded triangles"), GivesTriMesh(*Loading, SavedData));
		FinishDistanceFieldAndMeshCardWork(Loading);
		Loading->ReleaseResources();
		FlushRenderingCommands();
		Loading->SetRenderData(MakeUnique<FStaticMeshRenderData>());
		UTEST_FALSE(TEXT("SetRenderData: the loaded data is dropped"), Loading->GetPartial<FStaticMeshEngineData>().ContainsPhysicsTriMeshData(/*bInUseAllTriData*/ true));
	}

	// A cook for Windows strips the data needed for cooking, so the cooked render data has no collision data.
	const ITargetPlatform* TargetPlatform = GetTargetPlatformManagerRef().FindTargetPlatform(TEXT("Windows"));
	if (TargetPlatform == nullptr)
	{
		AddInfo(TEXT("No Windows target platform: the cooked stream isn't checked."));
		return true;
	}
	FStaticMeshRenderData& CookedRenderData = UStaticMesh::GetPlatformStaticMeshRenderData(Saved, TargetPlatform);
	FlushRenderingCommands();
	TArray<uint8> CookedBytes;
	{
		FMemoryWriter CookWriter(CookedBytes, /*bIsPersistent=*/ true);
		UPackage* Package = Saved->GetPackage();
		FObjectSaveContextData SaveContextData(Package, TargetPlatform, TEXT(""), SAVE_None);
		FObjectSavePackageSerializeContext SerializeContext(SaveContextData);
		FArchiveCookContext CookContext(Package, UE::Cook::ECookType::ByTheBook, UE::Cook::ECookingDLC::No, TargetPlatform, nullptr);
		FArchiveSavePackageData SavePackageData(SerializeContext, TargetPlatform, &CookContext);
		CookWriter.SetSavePackageData(&SavePackageData);
		UE::StaticMesh::FRenderDataEngine::Serialize(CookedRenderData, CookWriter, Saved, /*bCooked=*/ true);
	}

	UPackage* CookedForEditorPackage = CreatePackage(*MakeUniqueObjectName(nullptr, UPackage::StaticClass(), TEXT("/Temp/StaticMeshExtensionCookedCookerCollisionTest")).ToString());
	CookedForEditorPackage->SetFlags(RF_Transient);
	CookedForEditorPackage->bIsCookedForEditor = true;
	UStaticMesh* CookedForEditorMesh = NewObject<UStaticMesh>(CookedForEditorPackage, NAME_None, RF_Transient);
	FStaticMeshRenderData CookedLoaded;
	FMemoryReader CookReader(CookedBytes, /*bIsPersistent=*/ true);
	CookReader.SetFilterEditorOnly(true);
	UE::StaticMesh::FRenderDataEngine::Serialize(CookedLoaded, CookReader, CookedForEditorMesh, /*bCooked=*/ true);
	UTEST_FALSE(TEXT("The cooked render data loads"), CookReader.IsError());
	UTEST_TRUE(TEXT("The whole cooked stream is read"), CookReader.AtEnd());
	UTEST_EQUAL(TEXT("Same LOD count"), CookedLoaded.LODResources.Num(), CookedRenderData.LODResources.Num());

	// A whole mesh cooked for Windows loads without collision data: the mesh drops what it kept, which a bigger cube's triangles show
	UStaticMesh* BigCube = CreateBuiltCube(100.0);
	const FTriMeshCollisionData BigCubeData = GetTriMeshData(*BigCube);
	TArray<uint8> BigCubeBytes;
	{
		FMemoryWriter BigCubeWriter(BigCubeBytes);
		Cast<IStaticMeshExtension>(BigCube)->SerializeExtension(BigCubeWriter, EStaticMeshSerializePoint::CookedPlatformData);
	}
	{
		TArray<uint8> CookedMeshBytes;
		{
			FObjectWriter MeshWriter(CookedMeshBytes);
			MeshWriter.SetFilterEditorOnly(true);
			UPackage* Package = Saved->GetPackage();
			FObjectSaveContextData SaveContextData(Package, TargetPlatform, TEXT(""), SAVE_None);
			FObjectSavePackageSerializeContext SerializeContext(SaveContextData);
			FArchiveCookContext CookContext(Package, UE::Cook::ECookType::ByTheBook, UE::Cook::ECookingDLC::No, TargetPlatform, nullptr);
			FArchiveSavePackageData SavePackageData(SerializeContext, TargetPlatform, &CookContext);
			MeshWriter.SetSavePackageData(&SavePackageData);
			Saved->Serialize(MeshWriter);
		}
		UStaticMesh* WindowsMesh = NewObject<UStaticMesh>(CookedForEditorPackage, NAME_None, RF_Transient);
		WindowsMesh->SetRenderData(MakeUnique<FStaticMeshRenderData>());
		{
			FMemoryReader BigCubeReader(BigCubeBytes);
			Cast<IStaticMeshExtension>(WindowsMesh)->SerializeExtension(BigCubeReader, EStaticMeshSerializePoint::CookedPlatformData);
		}
		UTEST_TRUE(TEXT("Before the Windows load: the mesh gives the bigger cube's triangles"), GivesTriMesh(*WindowsMesh, BigCubeData));
		FObjectReader MeshReader(CookedMeshBytes);
		MeshReader.SetFilterEditorOnly(true);
		WindowsMesh->Serialize(MeshReader);
		UTEST_FALSE(TEXT("Windows mesh: the stream loads"), MeshReader.IsError());
		UTEST_TRUE(TEXT("Windows mesh: the whole stream is read"), MeshReader.AtEnd());
		UTEST_NOT_NULL(TEXT("Windows mesh: render data"), WindowsMesh->GetRenderData());
		UTEST_FALSE(TEXT("Windows mesh: the kept collision data is dropped"), GivesTriMesh(*WindowsMesh, BigCubeData));
	}

	// A cook for a platform that can cook packages (WindowsEditor) keeps the data needed for cooking: a whole mesh cooked for it loads with
	// the saved mesh's collision data, which the swap to the loaded render data keeps.
	const ITargetPlatform* EditorPlatform = GetTargetPlatformManagerRef().FindTargetPlatform(TEXT("WindowsEditor"));
	if (EditorPlatform == nullptr || !EditorPlatform->SupportsFeature(ETargetPlatformFeatures::CanCookPackages))
	{
		AddInfo(TEXT("No WindowsEditor target platform that cooks packages: the mesh's cooked load isn't checked."));
		return true;
	}
	// The saved mesh keeps a bigger cube's collision data, so the loaded data differs from what the loaded render data gives
	{
		FMemoryReader BigCubeReader(BigCubeBytes);
		Cast<IStaticMeshExtension>(Saved)->SerializeExtension(BigCubeReader, EStaticMeshSerializePoint::CookedPlatformData);
	}
	UTEST_TRUE(TEXT("The saved mesh gives the bigger cube's triangles"), GivesTriMesh(*Saved, BigCubeData));
	UStaticMesh::GetPlatformStaticMeshRenderData(Saved, EditorPlatform);
	FlushRenderingCommands();
	TArray<uint8> CookedMeshBytes;
	{
		FObjectWriter MeshWriter(CookedMeshBytes);
		UPackage* Package = Saved->GetPackage();
		FObjectSaveContextData SaveContextData(Package, EditorPlatform, TEXT(""), SAVE_None);
		FObjectSavePackageSerializeContext SerializeContext(SaveContextData);
		FArchiveCookContext CookContext(Package, UE::Cook::ECookType::ByTheBook, UE::Cook::ECookingDLC::No, EditorPlatform, nullptr);
		FArchiveSavePackageData SavePackageData(SerializeContext, EditorPlatform, &CookContext);
		MeshWriter.SetSavePackageData(&SavePackageData);
		Saved->Serialize(MeshWriter);
	}
	UStaticMesh* CookedMesh = NewObject<UStaticMesh>(CookedForEditorPackage, NAME_None, RF_Transient);
	{
		FObjectReader MeshReader(CookedMeshBytes);
		CookedMesh->Serialize(MeshReader);
		UTEST_FALSE(TEXT("Cooked mesh: the stream loads"), MeshReader.IsError());
		UTEST_TRUE(TEXT("Cooked mesh: the whole stream is read"), MeshReader.AtEnd());
	}
	UTEST_NOT_NULL(TEXT("Cooked mesh: render data"), CookedMesh->GetRenderData());
	UTEST_TRUE(TEXT("Cooked mesh: the collision data loaded with the render data is kept"), GivesTriMesh(*CookedMesh, BigCubeData));
	return true;
}

/**
 * Every static mesh has an IStaticMeshRenderResources, which Engine implements in its own partial of UStaticMesh: it serializes the render
 * data as the Engine render data code does, initializes and releases its resources and frees the vertex factories. The Engine render
 * data code resolves the section info.
 */
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FStaticMeshRenderResourcesTest, "Editor.Meshes.StaticMesh.RenderResources", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FStaticMeshRenderResourcesTest::RunTest(const FString& Parameters)
{
	using namespace UE::Private::StaticMeshExtensionTest;

	UStaticMesh* StaticMesh = CreateBuiltCube(50.0);
	IStaticMeshRenderResources* RenderResources = Cast<IStaticMeshRenderResources>(StaticMesh);
	UTEST_NOT_NULL(TEXT("The mesh has render resources"), RenderResources);
	UTEST_TRUE(TEXT("The render resources aren't the extension"), static_cast<void*>(RenderResources) != static_cast<void*>(Cast<IStaticMeshExtension>(StaticMesh)));
	FStaticMeshRenderData* RenderData = StaticMesh->GetRenderData();
	UTEST_NOT_NULL(TEXT("Render data"), RenderData);
	// The render thread may still be initializing the render data the test serializes
	FlushRenderingCommands();

	// Serialize writes what the Engine render data code writes
	TArray<uint8> InterfaceBytes;
	{
		FMemoryWriter Writer(InterfaceBytes);
		RenderResources->SerializeRenderData(*RenderData, Writer, /*bCooked*/ false);
	}
	TArray<uint8> EngineBytes;
	{
		FMemoryWriter Writer(EngineBytes);
		UE::StaticMesh::FRenderDataEngine::Serialize(*RenderData, Writer, StaticMesh, /*bCooked*/ false);
	}
	UTEST_TRUE(TEXT("Serialize: some bytes"), InterfaceBytes.Num() > 0);
	UTEST_TRUE(TEXT("Serialize: the Engine render data's bytes"), InterfaceBytes == EngineBytes);
	{
		FStaticMeshRenderData Loaded;
		FMemoryReader Reader(InterfaceBytes);
		RenderResources->SerializeRenderData(Loaded, Reader, /*bCooked*/ false);
		UTEST_TRUE(TEXT("Serialize: the whole stream is read"), Reader.AtEnd());
		UTEST_EQUAL(TEXT("Serialize: same LOD count"), Loaded.LODResources.Num(), RenderData->LODResources.Num());
	}

	// Resolve section info through the editor interface used in the cook's post load.
	UTEST_TRUE(TEXT("The render data has a LOD"), RenderData->LODResources.Num() > 0);
	const float ScreenSize = RenderData->ScreenSize[0].Default;
	RenderData->ScreenSize[0].Default = -1.0f;
	IStaticMeshBuildEditorEvents::Get(StaticMesh).ResolveSectionInfo(*RenderData);
	UTEST_EQUAL(TEXT("ResolveSectionInfo: the first LOD's screen size is set again"), RenderData->ScreenSize[0].Default, ScreenSize);

	// Release and init
	FinishDistanceFieldAndMeshCardWork(StaticMesh);
	if (!StaticMesh->AreRenderingResourcesInitialized())
	{
		AddInfo(TEXT("The mesh's rendering resources aren't initialized (no RHI): init, release and the vertex factories aren't checked."));
		return true;
	}
	RenderResources->ReleaseRenderResources(*RenderData);
	FlushRenderingCommands();
	UTEST_FALSE(TEXT("ReleaseRenderResources: the render data isn't initialized"), RenderData->IsInitialized());
	RenderResources->InitRenderResources(*RenderData);
	FlushRenderingCommands();
	UTEST_TRUE(TEXT("InitRenderResources: the render data is initialized"), RenderData->IsInitialized());
	UTEST_TRUE(TEXT("InitRenderResources: vertex factories"), UE::StaticMesh::GetLODVertexFactories(*RenderData).Num() > 0);

	// FreeVertexFactories, on released render data
	RenderResources->ReleaseRenderResources(*RenderData);
	FlushRenderingCommands();
	UTEST_TRUE(TEXT("Release keeps the factory array alive for render thread readers"), UE::StaticMesh::GetLODVertexFactories(*RenderData).Num() > 0);
	RenderResources->FreeVertexFactories(*RenderData);
	UTEST_EQUAL(TEXT("FreeVertexFactories: none"), UE::StaticMesh::GetLODVertexFactories(*RenderData).Num(), 0);
	// The mesh still counts its resources as initialized and releases them when it is destroyed
	RenderResources->InitRenderResources(*RenderData);
	FlushRenderingCommands();
	UTEST_TRUE(TEXT("InitRenderResources after FreeVertexFactories: the vertex factories are made again"), UE::StaticMesh::GetLODVertexFactories(*RenderData).Num() > 0);

	// The garbage collector destroys a mesh with vertex factories: the partial frees them before the render data goes with the mesh. The
	// freed memory can't be read after the mesh is gone, so only the destruction itself is checked.
	TWeakObjectPtr<UStaticMesh> Destroyed = CreateBuiltCube(50.0);
	FinishDistanceFieldAndMeshCardWork(Destroyed.Get());
	UTEST_TRUE(TEXT("Destroyed mesh: vertex factories before"), UE::StaticMesh::GetLODVertexFactories(*Destroyed->GetRenderData()).Num() > 0);
	Destroyed->MarkAsGarbage();
	UTEST_TRUE(TEXT("Destroyed mesh: still there before the garbage collection"), Destroyed.IsValid(/*bEvenIfGarbage*/ true));
	CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
	UTEST_FALSE(TEXT("Destroyed mesh: gone"), Destroyed.IsValid(/*bEvenIfGarbage*/ true));
	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
