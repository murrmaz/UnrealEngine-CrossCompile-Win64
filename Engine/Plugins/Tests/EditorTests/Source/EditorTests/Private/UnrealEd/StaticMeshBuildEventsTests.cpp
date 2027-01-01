// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Algo/Count.h"
#include "AssetCompilingManager.h"
#include "Components/StaticMeshComponent.h"
#include "Cooker/CookDependency.h"
#include "Cooker/CookEvents.h"
#include "CoreMinimal.h"
#include "DerivedDataCacheKey.h"
#include "DerivedDataCacheKeyProxy.h"
#include "DistanceFieldAtlas.h"
#include "Editor.h"
#include "Editor/IEditorMeshBuilderProvider.h"
#include "Engine/Engine.h"
#include "Engine/StaticMesh.h"
#include "Engine/StaticMeshActor.h"
#include "Engine/StaticMeshBuildEditorEvents.h"
#include "Engine/StaticMeshDerivedDataEvents.h"
#include "Engine/StaticMeshSocket.h"
#include "Engine/StaticMeshSocketFunctions.h"
#include "Engine/StaticMeshSourceData.h"
#include "Hash/Blake3.h"
#include "Interfaces/ITargetPlatform.h"
#include "Interfaces/ITargetPlatformManagerModule.h"
#include "Materials/Material.h"
#include "Math/ScaleRotationTranslationMatrix.h"
#include "MaterialDomain.h"
#include "MeshCardBuild.h"
#include "MeshDescription.h"
#include "MeshUtilities.h"
#include "Misc/App.h"
#include "Misc/AutomationTest.h"
#include "Misc/ConfigCacheIni.h"
#include "Misc/ScopedCVar.h"
#include "Misc/ScopeExit.h"
#include "Modules/ModuleManager.h"
#include "NaniteBuilder.h"
#include "PhysicsEngine/BodySetup.h"
#include "PreviewScene.h"
#include "ScopedTransaction.h"
#include "StaticMeshBuild/IStaticMeshBuildHost.h"
#include "StaticMeshBuild/StaticMeshBuildEvents.h"
#include "StaticMeshBuildParameters.h"
#include "StaticMeshCompiler.h"
#include "StaticMeshDerivedData.h"
#include "StaticMeshDescription.h"
#include "StaticMeshEditorData.h"
#include "StaticMeshEngineData.h"
#include "StaticMeshEngineRenderData.h"
#include "StaticMeshLODGroup.h"
#include "StaticMeshNaniteBuildData.h"
#include "StaticMeshResources.h"
#include "UObject/AssetRegistryTagsContext.h"
#include "UObject/DevObjectVersion.h"
#include "UObject/ObjectSaveContext.h"
#include "UObject/Package.h"

#include <atomic>

#if WITH_DEV_AUTOMATION_TESTS

namespace UE::Private::StaticMeshBuildEventsTest
{

UStaticMesh* CreateCubeMesh()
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

	// The mesh description id is its content hash rather than a new guid, so the derived data key is the same on every run.
	UStaticMesh::FCommitMeshDescriptionParams Params;
	Params.bUseHashAsGuid = true;
	Params.bMarkPackageDirty = false;
	EditorData.CommitMeshDescription(0, Params);
	return StaticMesh;
}

// Counts the build notifications a mesh sends, which the build's first and last steps broadcast.
struct FBuildNotificationCounter
{
	int32 NumPreBuild = 0;
	int32 NumPostBuild = 0;

	void Watch(UStaticMesh* StaticMesh)
	{
		StaticMesh->OnPreMeshBuild().AddLambda([this](UStaticMesh*) { ++NumPreBuild; });
		StaticMesh->OnPostMeshBuild().AddLambda([this](UStaticMesh*) { ++NumPostBuild; });
	}
};

const FString& GetRenderDataKey(const UStaticMesh* StaticMesh)
{
	return StaticMesh->GetPartial<FStaticMeshDerivedData>().GetRenderDataDerivedDataKey();
}

bool HasBuiltRenderData(const UStaticMesh* StaticMesh)
{
	const FStaticMeshRenderData* RenderData = StaticMesh->GetRenderData();
	return RenderData && RenderData->LODResources.Num() > 0 && !GetRenderDataKey(StaticMesh).IsEmpty() && RenderData->LODResources[0].GetNumVertices() > 0;
}

} // namespace UE::Private::StaticMeshBuildEventsTest

/**
 * Builds static meshes through UStaticMesh::Build and BatchBuild, which forward to the editor events partial, on each path
 * the build takes: synchronous (errors requested), asynchronous through the compiling manager, and the threaded batch of
 * several meshes. Each build must run all three steps: the collision setup of the first step, the render data of the
 * second, and the build notifications that the first and last steps send.
 */
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FStaticMeshBuildEventsTest, "Editor.Meshes.StaticMesh.BuildEvents", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FStaticMeshBuildEventsTest::RunTest(const FString& Parameters)
{
	using namespace UE::Private::StaticMeshBuildEventsTest;

	// Synchronous: requesting errors keeps the build off the compiling manager.
	{
		UStaticMesh* StaticMesh = CreateCubeMesh();
		FBuildNotificationCounter Counter;
		Counter.Watch(StaticMesh);

		TArray<FText> Errors;
		StaticMesh->Build(/*bInSilent*/ true, &Errors);

		UTEST_FALSE(TEXT("Synchronous build: the mesh is not left compiling"), StaticMesh->IsCompiling());
		UTEST_TRUE(TEXT("Synchronous build: render data was built"), HasBuiltRenderData(StaticMesh));
		UTEST_NOT_NULL(TEXT("Synchronous build: the first step created the body setup"), StaticMesh->GetPartial<FStaticMeshEngineData>().GetBodySetup());
		UTEST_EQUAL(TEXT("Synchronous build: one pre-build notification"), Counter.NumPreBuild, 1);
		UTEST_EQUAL(TEXT("Synchronous build: one post-build notification"), Counter.NumPostBuild, 1);
	}

	// Asynchronous: without an error list the build may go through the compiling manager, which finishes it here.
	{
		UStaticMesh* StaticMesh = CreateCubeMesh();
		FBuildNotificationCounter Counter;
		Counter.Watch(StaticMesh);

		StaticMesh->Build(/*bInSilent*/ true);
		FStaticMeshCompilingManager::Get().FinishCompilation({ StaticMesh });

		UTEST_FALSE(TEXT("Asynchronous build: the mesh is not left compiling"), StaticMesh->IsCompiling());
		UTEST_TRUE(TEXT("Asynchronous build: render data was built"), HasBuiltRenderData(StaticMesh));
		UTEST_NOT_NULL(TEXT("Asynchronous build: the first step created the body setup"), StaticMesh->GetPartial<FStaticMeshEngineData>().GetBodySetup());
		UTEST_EQUAL(TEXT("Asynchronous build: one pre-build notification"), Counter.NumPreBuild, 1);
		UTEST_EQUAL(TEXT("Asynchronous build: one post-build notification"), Counter.NumPostBuild, 1);
	}

	// Batch of several meshes with errors requested: the threaded path, which reports each mesh to the progress callback.
	{
		TArray<UStaticMesh*> StaticMeshes = { CreateCubeMesh(), CreateCubeMesh(), CreateCubeMesh() };
		FBuildNotificationCounter Counter;
		for (UStaticMesh* StaticMesh : StaticMeshes)
		{
			Counter.Watch(StaticMesh);
		}

		TArray<UStaticMesh*> ReportedMeshes;
		TArray<FText> Errors;
		UStaticMesh::BatchBuild(StaticMeshes, /*bInSilent*/ true,
			[&ReportedMeshes](UStaticMesh* StaticMesh) { ReportedMeshes.Add(StaticMesh); return true; }, &Errors);

		for (UStaticMesh* StaticMesh : StaticMeshes)
		{
			UTEST_TRUE(TEXT("Batch build: render data was built"), HasBuiltRenderData(StaticMesh));
			UTEST_TRUE(TEXT("Batch build: the progress callback saw the mesh"), ReportedMeshes.Contains(StaticMesh));
		}
		UTEST_EQUAL(TEXT("Batch build: one pre-build notification per mesh"), Counter.NumPreBuild, StaticMeshes.Num());
		UTEST_EQUAL(TEXT("Batch build: one post-build notification per mesh"), Counter.NumPostBuild, StaticMeshes.Num());
	}

	// A batch with nothing to build, which includes a null entry and the class default object, builds nothing.
	{
		UStaticMesh* DefaultMesh = GetMutableDefault<UStaticMesh>();
		UStaticMesh::BatchBuild({ nullptr, DefaultMesh }, /*bInSilent*/ true);
		UTEST_FALSE(TEXT("The class default object is not built"), HasBuiltRenderData(DefaultMesh));
	}

	return true;
}

/**
 * The builder version flags of IEditorMeshBuilderProvider::AppendToDDCKey append exactly the builder version that the
 * static mesh derived data key reads from that builder, and nothing else.
 */
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FStaticMeshBuilderVersionKeyFlagsTest, "Editor.Meshes.StaticMesh.BuilderVersionKeyFlags", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FStaticMeshBuilderVersionKeyFlagsTest::RunTest(const FString& Parameters)
{
	IEditorMeshBuilderProvider* Provider = GetEditorMeshBuilderProvider();
	UTEST_NOT_NULL(TEXT("Mesh builder provider"), Provider);

	const FString Prefix(TEXT("Prefix_"));

	FString StaticMeshKey = Prefix;
	Provider->AppendToDDCKey(nullptr, StaticMeshKey, EMeshBuilderDDCKeyFlags::StaticMeshBuildVersion);
	const FString MeshUtilitiesVersion = FModuleManager::LoadModuleChecked<IMeshUtilities>(TEXT("MeshUtilities")).GetVersionString();
	UTEST_FALSE(TEXT("The mesh utilities version is not empty"), MeshUtilitiesVersion.IsEmpty());
	UTEST_EQUAL(TEXT("StaticMeshBuildVersion appends the mesh utilities version"), StaticMeshKey, Prefix + MeshUtilitiesVersion);

	FString NaniteKey = Prefix;
	Provider->AppendToDDCKey(nullptr, NaniteKey, EMeshBuilderDDCKeyFlags::NaniteBuildVersion);
	const FString NaniteVersion = Nanite::IBuilderModule::Get().GetVersionString();
	UTEST_FALSE(TEXT("The Nanite builder version is not empty"), NaniteVersion.IsEmpty());
	UTEST_EQUAL(TEXT("NaniteBuildVersion appends the Nanite builder version"), NaniteKey, Prefix + NaniteVersion);

	// The version flags ignore the per-platform flags: a combination appends the same version.
	FString CombinedKey = Prefix;
	Provider->AppendToDDCKey(nullptr, CombinedKey, EMeshBuilderDDCKeyFlags::StaticMeshBuildVersion | EMeshBuilderDDCKeyFlags::NoOfflineRayTracingData);
	UTEST_EQUAL(TEXT("StaticMeshBuildVersion ignores the other flags"), CombinedKey, StaticMeshKey);

	return true;
}

/**
 * The whole render data derived data key of a fixed cube mesh, built for the running editor platform, pinned so that any
 * change to the key's inputs or their order fails here. A version bump fails too: update the string with the new key then.
 * The diagnostic key salt must change the key while it is set and leave it unchanged once cleared. The key also holds what the editor loads (the
 * engine config, console variables and the builder plugins' versions), so a failure with no code change points at a local
 * override. The string is a Win64 capture; the ray tracing part at the end of the key depends on the project and isn't pinned.
 */
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FStaticMeshDerivedDataKeyIsStableTest, "Editor.Meshes.StaticMesh.DerivedDataKeyIsStable", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FStaticMeshDerivedDataKeyIsStableTest::RunTest(const FString& Parameters)
{
	using namespace UE::Private::StaticMeshBuildEventsTest;

#if PLATFORM_WINDOWS
	UStaticMesh* StaticMesh = CreateCubeMesh();
	TArray<FText> Errors;
	StaticMesh->Build(/*bInSilent*/ true, &Errors);
	UTEST_TRUE(TEXT("Render data was built"), HasBuiltRenderData(StaticMesh));

	const FString Key = GetRenderDataKey(StaticMesh);
	AddInfo(FString::Printf(TEXT("Static mesh derived data key: %s"), *Key));

	// The key ends with the ray tracing part, from "_RT" on, which holds the project's ray tracing settings (it reads
	// "_RT00__PLR_IB0" in an engine-only editor and differs in projects that enable ray tracing), so only the part before it
	// is pinned. The whole key must still be the same on every unsalted build below.
	const int32 RayTracingPartIndex = Key.Find(TEXT("_RT"), ESearchCase::CaseSensitive, ESearchDir::FromEnd);
	UTEST_TRUE(TEXT("The key has a ray tracing part"), RayTracingPartIndex != INDEX_NONE);
	const FString ExpectedKeyBeforeRayTracing = FString(TEXT("STATICMESH_47F54CF146E94856A4B2088595534812_228332BAE0224DD294E232B87D83948FQuadricMeshReduction_V2$2e1_"))
		+ TEXT("10D77C1AFE16143292A826B30A80E19F82X010000000100000001000000000000000100000001000000000000000000000000000000010000004000000000")
		+ TEXT("00000001000000000000000000F03F000000000000F03F000000000000F03F0000803F00000000050000004E6F6E65000C00000030000000803FFFFFFFFF")
		+ TEXT("0000803FFFFFFFFF0000000000000041000000000000A0420303030000000000000000");
	UTEST_EQUAL(TEXT("Static mesh derived data key before the ray tracing part"), Key.Left(RayTracingPartIndex), ExpectedKeyBeforeRayTracing);
	const FString ExpectedKey = Key;

	// The diagnostic salt goes into the key while set, and clearing it brings the pinned key back.
	{
		ON_SCOPE_EXIT { UE::StaticMesh::SetDiagnosticDDCKeySalt(FStringView()); };
		UE::StaticMesh::SetDiagnosticDDCKeySalt(TEXT("StaticMeshDerivedDataKeyIsStableTest"));
		UTEST_EQUAL(TEXT("The salt reads back"), UE::StaticMesh::GetDiagnosticDDCKeySalt(), FString(TEXT("StaticMeshDerivedDataKeyIsStableTest")));
		StaticMesh->Build(/*bInSilent*/ true, &Errors);
		UTEST_TRUE(TEXT("Salted: render data was built"), HasBuiltRenderData(StaticMesh));
		UTEST_NOT_EQUAL(TEXT("Salted: the key differs"), GetRenderDataKey(StaticMesh), ExpectedKey);
	}
	UTEST_TRUE(TEXT("The salt is cleared"), UE::StaticMesh::GetDiagnosticDDCKeySalt().IsEmpty());
	StaticMesh->Build(/*bInSilent*/ true, &Errors);
	UTEST_EQUAL(TEXT("Unsalted again: the pinned key"), GetRenderDataKey(StaticMesh), ExpectedKey);
#endif // PLATFORM_WINDOWS

	return true;
}

/**
 * The class schema hash of UStaticMesh decides when cooked static mesh packages are invalidated. Its code adds, after its
 * parent's code, the render data version (with the mesh utilities version, which names the project's mesh reduction module),
 * the Nanite builder version (a guid, then suffixes from the project's Nanite console variables), the mesh card and
 * distance field constants, which come from console variables that a project's ini files can set, and the card
 * representation cook version; the editor ini's [AppendToClassSchema] text for the class and its parents follows. The test
 * rebuilds the hash from those inputs, and pins only the render data version guid, the Nanite builder guid and the card
 * representation cook version, which no project setting changes. A version bump fails the pin: update the value then.
 */
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FStaticMeshClassSchemaIsStableTest, "Editor.Meshes.StaticMesh.ClassSchemaIsStable", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FStaticMeshClassSchemaIsStableTest::RunTest(const FString& Parameters)
{
	const auto HashOf = [](TFunctionRef<void(FAppendToClassSchemaContext&)> Append) -> FString
	{
		FBlake3 Hasher;
		FAppendToClassSchemaContext Context(&Hasher);
		Append(Context);
		return LexToString(Hasher.Finalize());
	};

	const FString Hash = HashOf([](FAppendToClassSchemaContext& Context) { UStaticMesh::StaticClass()->CallAppendToClassSchema(Context); });
	AddInfo(FString::Printf(TEXT("Static mesh class schema hash: %s"), *Hash));

	IEditorMeshBuilderProvider* Provider = GetEditorMeshBuilderProvider();
	UTEST_NOT_NULL(TEXT("A mesh builder provider is registered"), Provider);

	FString StaticMeshVersion = FDevSystemGuids::GetSystemGuid(FDevSystemGuids::Get().STATICMESH_DERIVEDDATA_VER).ToString() + TEXT("_");
	Provider->AppendToDDCKey(nullptr, StaticMeshVersion, EMeshBuilderDDCKeyFlags::StaticMeshBuildVersion);
	FString NaniteBuilderVersion;
	Provider->AppendToDDCKey(nullptr, NaniteBuilderVersion, EMeshBuilderDDCKeyFlags::NaniteBuildVersion);

	const auto AppendVersions = [&StaticMeshVersion, &NaniteBuilderVersion](FAppendToClassSchemaContext& Context)
	{
		UStaticMesh::Super::AppendToClassSchema(Context);
		Context.Update(*StaticMeshVersion, StaticMeshVersion.Len() * sizeof(TCHAR));
		Context.Update(*NaniteBuilderVersion, NaniteBuilderVersion.Len() * sizeof(TCHAR));
	};
	const auto AppendConstants = [&AppendVersions](FAppendToClassSchemaContext& Context)
	{
		AppendVersions(Context);
		AppendMeshCardConstantsToClassSchema(Context);
		AppendDistanceFieldConstantsToClassSchema(Context);
	};
	const auto AppendCode = [&AppendConstants](FAppendToClassSchemaContext& Context)
	{
		AppendConstants(Context);
		// Mirrors StaticMeshCardRepresentationForCookVersion in StaticMeshBuildEditorEvents.h; a bump there fails this test, like the version pins below.
		const int32 CardRepresentationForCookVersion = 1;
		Context.Update(&CardRepresentationForCookVersion, sizeof(CardRepresentationForCookVersion));
	};

	// The class's code adds exactly these inputs, in this order, after its parent's.
	const FString CodeHash = HashOf([](FAppendToClassSchemaContext& Context) { UStaticMesh::AppendToClassSchema(Context); });
	UTEST_EQUAL(TEXT("The class's code adds the versions, the mesh card and distance field constants and the card cook version after its parent's"), HashOf(AppendCode), CodeHash);
	UTEST_NOT_EQUAL(TEXT("The static mesh adds to its parent's class schema"), HashOf([](FAppendToClassSchemaContext& Context) { UStaticMesh::Super::AppendToClassSchema(Context); }), CodeHash);
	UTEST_NOT_EQUAL(TEXT("The mesh card and distance field constants are in the class schema"), HashOf(AppendVersions), CodeHash);
	UTEST_NOT_EQUAL(TEXT("The card cook version is in the class schema"), HashOf(AppendConstants), CodeHash);

	// The class schema is the code's inputs, then the [AppendToClassSchema] editor ini text of the class and of each parent.
	const FString ExpectedHash = HashOf([&AppendCode](FAppendToClassSchemaContext& Context)
	{
		AppendCode(Context);
		for (const UClass* Class = UStaticMesh::StaticClass(); Class; Class = Class->GetSuperClass())
		{
			FString AppendText;
			if (GConfig->GetString(TEXT("AppendToClassSchema"), *Class->GetPathName(), AppendText, GEditorIni))
			{
				AppendText.TrimStartAndEndInline();
				if (!AppendText.IsEmpty())
				{
					Context.Update(*AppendText, AppendText.Len() * sizeof(TCHAR));
				}
			}
		}
	});
	UTEST_EQUAL(TEXT("The class schema is the code's inputs, then the classes' ini text"), ExpectedHash, Hash);

	AddInfo(FString::Printf(TEXT("Static mesh class schema versions: %s %s"), *StaticMeshVersion, *NaniteBuilderVersion));
#if PLATFORM_WINDOWS
	UTEST_EQUAL(TEXT("Static mesh render data version"), FDevSystemGuids::GetSystemGuid(FDevSystemGuids::Get().STATICMESH_DERIVEDDATA_VER).ToString(), FString(TEXT("47F54CF146E94856A4B2088595534812")));
	UTEST_TRUE(TEXT("Nanite builder version guid"), NaniteBuilderVersion.StartsWith(TEXT("B17DEE07-8E78-0119-69D6-481510F8F497_"), ESearchCase::CaseSensitive));
#endif // PLATFORM_WINDOWS

	return true;
}

namespace UE::Private::StaticMeshBuildEventsTest
{

// Polls IsCachedCookedPlatformDataLoaded the way the cooker does, finishing the mesh's async work between polls.
bool WaitForCookedPlatformData(UStaticMesh* StaticMesh, const ITargetPlatform* Platform)
{
	const double EndTime = FPlatformTime::Seconds() + 120.0;
	while (!StaticMesh->IsCachedCookedPlatformDataLoaded(Platform))
	{
		if (FPlatformTime::Seconds() > EndTime)
		{
			return false;
		}
		FAssetCompilingManager::Get().ProcessAsyncTasks();
		FPlatformProcess::Sleep(0.01f);
	}
	return true;
}

TArray<FStaticMeshRenderData*> GetCachedPlatformRenderData(UStaticMesh* StaticMesh)
{
	TArray<FStaticMeshRenderData*> CachedRenderData;
	StaticMesh->GetPartial<FStaticMeshDerivedData>().ForEachCachedPlatformRenderData([&CachedRenderData](FStaticMeshRenderData& RenderData)
	{
		CachedRenderData.Add(&RenderData);
	});
	return CachedRenderData;
}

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

bool HasRenderDataForPlatform(UStaticMesh* StaticMesh, const ITargetPlatform* Platform)
{
	const FStaticMeshDerivedData& Events = StaticMesh->GetPartial<FStaticMeshDerivedData>();
	TArray<FStaticMeshRenderData*> RenderData = GetCachedPlatformRenderData(StaticMesh);
	RenderData.Add(StaticMesh->GetRenderData());
	for (const FStaticMeshRenderData* Entry : RenderData)
	{
		const FStaticMeshRenderDataBuildData* BuildData = Entry ? Events.FindBuildData(*Entry) : nullptr;
		if (BuildData && BuildData->SupportedPlatforms.Contains(Platform))
		{
			return true;
		}
	}
	return false;
}

} // namespace UE::Private::StaticMeshBuildEventsTest

/**
 * Caches render data for target platforms through the cook entry points of UStaticMesh, which forward to the editor events
 * partial: the running platform's render data is the editor's own, another platform's goes into the cached list and is
 * dropped by ClearAllCachedCookedPlatformData, the cooker's load poll finishes, and UE::StaticMesh::CacheRenderData builds
 * the same render data as the editor build.
 */
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FStaticMeshCookedPlatformDataTest, "Editor.Meshes.StaticMesh.CookedPlatformData", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FStaticMeshCookedPlatformDataTest::RunTest(const FString& Parameters)
{
	using namespace UE::Private::StaticMeshBuildEventsTest;

	ITargetPlatformManagerModule& TargetPlatformManager = GetTargetPlatformManagerRef();
	const ITargetPlatform* RunningPlatform = TargetPlatformManager.GetRunningTargetPlatform();
	UTEST_NOT_NULL(TEXT("Running target platform"), RunningPlatform);

	UStaticMesh* StaticMesh = CreateCubeMesh();
	TArray<FText> Errors;
	StaticMesh->Build(/*bInSilent*/ true, &Errors);
	UTEST_TRUE(TEXT("Render data was built"), HasBuiltRenderData(StaticMesh));

	// The running platform shares the editor's render data.
	FStaticMeshRenderData& RunningRenderData = UStaticMesh::GetPlatformStaticMeshRenderData(StaticMesh, RunningPlatform);
	UTEST_TRUE(TEXT("The running platform uses the editor render data"), &RunningRenderData == StaticMesh->GetRenderData());
	const FStaticMeshRenderDataBuildData* RunningBuildData = StaticMesh->GetPartial<FStaticMeshDerivedData>().FindBuildData(RunningRenderData);
	UTEST_NOT_NULL(TEXT("The editor render data has build data"), RunningBuildData);
	UTEST_TRUE(TEXT("The running platform is a supported platform of it"), RunningBuildData->SupportedPlatforms.Contains(RunningPlatform));

	// The cooker's sequence for the running platform.
	StaticMesh->BeginCacheForCookedPlatformData(RunningPlatform);
	UTEST_TRUE(TEXT("The cooked platform data of the running platform finishes loading"), WaitForCookedPlatformData(StaticMesh, RunningPlatform));
	StaticMesh->ClearCachedCookedPlatformData(RunningPlatform);
	StaticMesh->WillNeverCacheCookedPlatformDataAgain();
	UTEST_TRUE(TEXT("Clearing the running platform keeps the editor render data"), HasBuiltRenderData(StaticMesh));

	// UE::StaticMesh::CacheRenderData builds the running platform's render data again, from the derived data cache.
	{
		FStaticMeshRenderData RenderData;
		FStaticMeshRenderDataBuildData BuildData;
		UE::StaticMesh::CacheRenderData(RenderData, BuildData, RunningPlatform, StaticMesh, RunningPlatform->GetStaticMeshLODSettings());
		// The distance field and mesh card work that CacheRenderData starts writes into this render data, so it must finish
		// before any check can return and destroy it.
		if (GDistanceFieldAsyncQueue)
		{
			GDistanceFieldAsyncQueue->BlockUntilBuildComplete(StaticMesh, /*bWarnIfBlocked*/ false);
		}
		if (GCardRepresentationAsyncQueue)
		{
			GCardRepresentationAsyncQueue->BlockUntilBuildComplete(StaticMesh, /*bWarnIfBlocked*/ false);
		}
		UTEST_EQUAL(TEXT("CacheRenderData: the caller's build data has the same key as the editor build"), BuildData.DerivedDataKey, GetRenderDataKey(StaticMesh));
		UTEST_TRUE(TEXT("CacheRenderData: the caller's build data has an estimated size"), BuildData.EstimatedCompressedSize > 0);
		UTEST_NULL(TEXT("CacheRenderData: the mesh holds no build data for a render data it doesn't own"), StaticMesh->GetPartial<FStaticMeshDerivedData>().FindBuildData(RenderData));
		UTEST_EQUAL(TEXT("CacheRenderData: same LOD count"), RenderData.LODResources.Num(), StaticMesh->GetRenderData()->LODResources.Num());
		UTEST_TRUE(TEXT("CacheRenderData: has LODs"), RenderData.LODResources.Num() > 0);
		UTEST_EQUAL(TEXT("CacheRenderData: same vertex count"), RenderData.LODResources[0].GetNumVertices(), StaticMesh->GetRenderData()->LODResources[0].GetNumVertices());
	}

	// A platform with a different key gets its own render data in the cached list.
	const ITargetPlatform* OtherPlatform = nullptr;
	for (const ITargetPlatform* Platform : TargetPlatformManager.GetTargetPlatforms())
	{
		if (Platform != RunningPlatform && &UStaticMesh::GetPlatformStaticMeshRenderData(StaticMesh, Platform) != StaticMesh->GetRenderData())
		{
			OtherPlatform = Platform;
			break;
		}
	}
	if (OtherPlatform)
	{
		AddInfo(FString::Printf(TEXT("Other platform: %s"), *OtherPlatform->PlatformName()));
		FStaticMeshRenderData& OtherRenderData = UStaticMesh::GetPlatformStaticMeshRenderData(StaticMesh, OtherPlatform);
		const TArray<FStaticMeshRenderData*> CachedRenderData = GetCachedPlatformRenderData(StaticMesh);
		UTEST_TRUE(TEXT("Other platform: its render data is the only cached one"), CachedRenderData.Num() == 1 && CachedRenderData[0] == &OtherRenderData);
		const FStaticMeshRenderDataBuildData* OtherBuildData = StaticMesh->GetPartial<FStaticMeshDerivedData>().FindBuildData(OtherRenderData);
		UTEST_NOT_NULL(TEXT("Other platform: its render data has build data"), OtherBuildData);
		UTEST_TRUE(TEXT("Other platform: its render data lists the platform"), OtherBuildData->SupportedPlatforms.Contains(OtherPlatform));
		UTEST_NOT_EQUAL(TEXT("Other platform: its key differs from the editor render data's"), OtherBuildData->DerivedDataKey, GetRenderDataKey(StaticMesh));
		UTEST_TRUE(TEXT("Other platform: its render data has LODs"), OtherRenderData.LODResources.Num() > 0);
		UTEST_TRUE(TEXT("Other platform: a second request returns the same render data"), &UStaticMesh::GetPlatformStaticMeshRenderData(StaticMesh, OtherPlatform) == &OtherRenderData);
		UTEST_TRUE(TEXT("Other platform: the cooked platform data finishes loading"), WaitForCookedPlatformData(StaticMesh, OtherPlatform));

		// A second platform with yet another key goes in front of the first one.
		for (const ITargetPlatform* Platform : TargetPlatformManager.GetTargetPlatforms())
		{
			if (Platform == RunningPlatform || Platform == OtherPlatform)
			{
				continue;
			}
			FStaticMeshRenderData& SecondRenderData = UStaticMesh::GetPlatformStaticMeshRenderData(StaticMesh, Platform);
			if (&SecondRenderData != StaticMesh->GetRenderData() && &SecondRenderData != &OtherRenderData)
			{
				AddInfo(FString::Printf(TEXT("Second platform: %s"), *Platform->PlatformName()));
				const TArray<FStaticMeshRenderData*> BothCached = GetCachedPlatformRenderData(StaticMesh);
				UTEST_TRUE(TEXT("Second platform: the most recently cached render data comes first"), BothCached.Num() == 2 && BothCached[0] == &SecondRenderData && BothCached[1] == &OtherRenderData);
				break;
			}
		}

		// The distance field and mesh card work of the cached render data writes into it, so it must finish before the clear frees it.
		FinishDistanceFieldAndMeshCardWork(StaticMesh);
		const SIZE_T SizeWithCachedPlatforms = StaticMesh->GetResourceSizeBytes(EResourceSizeMode::EstimatedTotal);
		StaticMesh->ClearAllCachedCookedPlatformData();
		UTEST_EQUAL(TEXT("ClearAllCachedCookedPlatformData empties the cached list"), GetCachedPlatformRenderData(StaticMesh).Num(), 0);
		UTEST_TRUE(TEXT("The cached platform render data counts in the mesh's resource size"), SizeWithCachedPlatforms > StaticMesh->GetResourceSizeBytes(EResourceSizeMode::EstimatedTotal));
		const FStaticMeshRenderDataBuildData* ClearedBuildData = StaticMesh->GetPartial<FStaticMeshDerivedData>().FindBuildData(*StaticMesh->GetRenderData());
		UTEST_NOT_NULL(TEXT("ClearAllCachedCookedPlatformData keeps the running build data"), ClearedBuildData);
		UTEST_EQUAL(TEXT("ClearAllCachedCookedPlatformData resets the attempt count"), ClearedBuildData->NumCacheAttempts, 0);
		UTEST_TRUE(TEXT("ClearAllCachedCookedPlatformData keeps the editor render data"), HasBuiltRenderData(StaticMesh));
	}
	else
	{
		AddInfo(TEXT("No target platform has a different render data key, so the cached list part was skipped."));
	}

	// PrepareDerivedDataForActiveTargetPlatforms caches render data for every active platform.
	StaticMesh->GetPartial<FStaticMeshDerivedData>().PrepareDerivedDataForActiveTargetPlatforms();
	for (const ITargetPlatform* Platform : TargetPlatformManager.GetActiveTargetPlatforms())
	{
		UTEST_TRUE(*FString::Printf(TEXT("Active platform %s has render data"), *Platform->PlatformName()),
			Platform == RunningPlatform || HasRenderDataForPlatform(StaticMesh, Platform));
	}

	// CacheDerivedData rebuilds the editor render data with the same key.
	const FString KeyBefore = GetRenderDataKey(StaticMesh);
	StaticMesh->GetPartial<FStaticMeshDerivedData>().CacheDerivedData();
	FStaticMeshCompilingManager::Get().FinishCompilation({ StaticMesh });
	UTEST_TRUE(TEXT("CacheDerivedData: render data was built"), HasBuiltRenderData(StaticMesh));
	UTEST_EQUAL(TEXT("CacheDerivedData: same key"), GetRenderDataKey(StaticMesh), KeyBefore);

	return true;
}

/**
 * Runs UStaticMesh::PostLoad on a built mesh, whose editor steps forward to the editor events partial: the post-load must
 * leave the mesh built, with a body setup and the same render data key.
 */
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FStaticMeshPostLoadEventsTest, "Editor.Meshes.StaticMesh.PostLoadEvents", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FStaticMeshPostLoadEventsTest::RunTest(const FString& Parameters)
{
	using namespace UE::Private::StaticMeshBuildEventsTest;

	UStaticMesh* StaticMesh = CreateCubeMesh();
	TArray<FText> Errors;
	StaticMesh->Build(/*bInSilent*/ true, &Errors);
	UTEST_TRUE(TEXT("Render data was built"), HasBuiltRenderData(StaticMesh));
	const FString Key = GetRenderDataKey(StaticMesh);

	StaticMesh->SetFlags(RF_NeedPostLoad);
	StaticMesh->ConditionalPostLoad();
	FStaticMeshCompilingManager::Get().FinishCompilation({ StaticMesh });

	UTEST_FALSE(TEXT("The post-load ran"), StaticMesh->HasAnyFlags(RF_NeedPostLoad));
	UTEST_FALSE(TEXT("The mesh is not left compiling"), StaticMesh->IsCompiling());
	UTEST_TRUE(TEXT("Render data was built"), HasBuiltRenderData(StaticMesh));
	UTEST_EQUAL(TEXT("Same render data key"), GetRenderDataKey(StaticMesh), Key);
	UTEST_NOT_NULL(TEXT("Body setup"), StaticMesh->GetPartial<FStaticMeshEngineData>().GetBodySetup());

	return true;
}

/**
 * The build data that the editor events partial keeps next to the owner's render data: the running render data's build data
 * belongs to that render data and is dropped once the owner holds another one, and caching the running render data again
 * brings it back. CopyCacheRetryData copies what a cache retry needs, and the mesh builder hands its outputs back through
 * the build parameters.
 */
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FStaticMeshRenderDataBuildDataTest, "Editor.Meshes.StaticMesh.RenderDataBuildData", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FStaticMeshRenderDataBuildDataTest::RunTest(const FString& Parameters)
{
	using namespace UE::Private::StaticMeshBuildEventsTest;

	const ITargetPlatform* RunningPlatform = GetTargetPlatformManagerRef().GetRunningTargetPlatform();
	UTEST_NOT_NULL(TEXT("Running target platform"), RunningPlatform);

	UStaticMesh* StaticMesh = CreateCubeMesh();
	TArray<FText> Errors;
	StaticMesh->Build(/*bInSilent*/ true, &Errors);
	UTEST_TRUE(TEXT("Render data was built"), HasBuiltRenderData(StaticMesh));

	FStaticMeshDerivedData& Events = StaticMesh->GetPartial<FStaticMeshDerivedData>();
	const FString Key = Events.GetRenderDataDerivedDataKey();

	// The running render data's build data.
	{
		const FStaticMeshRenderDataBuildData* BuildData = Events.FindBuildData(*StaticMesh->GetRenderData());
		UTEST_NOT_NULL(TEXT("The running render data has build data"), BuildData);
		UTEST_EQUAL(TEXT("Its key is the running render data key"), BuildData->DerivedDataKey, Key);
		UTEST_TRUE(TEXT("The running render data has an estimated size"), Events.GetEstimatedCompressedSize() > 0);
		UTEST_EQUAL(TEXT("The estimated size is the build data's"), Events.GetEstimatedCompressedSize(), BuildData->EstimatedCompressedSize);
		UTEST_EQUAL(TEXT("Nothing is cached for other platforms after a build"), GetCachedPlatformRenderData(StaticMesh).Num(), 0);
	}

	// Another running render data drops the build data of the previous one. The distance field and mesh card work of the
	// build writes into the running render data, so it must finish first.
	FinishDistanceFieldAndMeshCardWork(StaticMesh);
	StaticMesh->ReleaseResources();
	FlushRenderingCommands();
	StaticMesh->SetRenderData(MakeUnique<FStaticMeshRenderData>());
	UTEST_TRUE(TEXT("Another running render data: no key"), Events.GetRenderDataDerivedDataKey().IsEmpty());
	UTEST_EQUAL(TEXT("Another running render data: no estimated size"), Events.GetEstimatedCompressedSize(), (uint64)0);
	const FStaticMeshRenderDataBuildData* EmptyBuildData = Events.FindBuildData(*StaticMesh->GetRenderData());
	UTEST_NOT_NULL(TEXT("Another running render data: its build data"), EmptyBuildData);
	UTEST_TRUE(TEXT("Another running render data: its build data is empty"), EmptyBuildData->DerivedDataKey.IsEmpty() && EmptyBuildData->SupportedPlatforms.IsEmpty() && EmptyBuildData->NumCacheAttempts == 0);

	// Caching the running render data brings its build data back, with the same key.
	StaticMesh->GetPartial<FStaticMeshDerivedData>().CacheRunningRenderData(RunningPlatform, RunningPlatform->GetStaticMeshLODSettings());
	FinishDistanceFieldAndMeshCardWork(StaticMesh);
	UTEST_EQUAL(TEXT("CacheRunningRenderData: the same key"), Events.GetRenderDataDerivedDataKey(), Key);
	UTEST_NOT_NULL(TEXT("CacheRunningRenderData: the running render data has build data"), Events.FindBuildData(*StaticMesh->GetRenderData()));
	UTEST_TRUE(TEXT("CacheRunningRenderData: the render data has LODs"), StaticMesh->GetRenderData()->LODResources.Num() > 0);
	StaticMesh->InitResources();

	// CopyCacheRetryData copies the key, the platforms and the attempt count, and leaves the estimated size.
	{
		FStaticMeshRenderDataBuildData Source;
		Source.DerivedDataKey = TEXT("Key");
		Source.SupportedPlatforms.Add(RunningPlatform);
		Source.NumCacheAttempts = 2;
		Source.EstimatedCompressedSize = 5;

		FStaticMeshRenderDataBuildData Target;
		Target.CopyCacheRetryData(Source);
		UTEST_EQUAL(TEXT("CopyCacheRetryData: the key"), Target.DerivedDataKey, Source.DerivedDataKey);
		UTEST_TRUE(TEXT("CopyCacheRetryData: the platforms"), Target.SupportedPlatforms.Num() == 1 && Target.SupportedPlatforms.Contains(RunningPlatform));
		UTEST_EQUAL(TEXT("CopyCacheRetryData: the attempt count"), Target.NumCacheAttempts, 2);
		UTEST_EQUAL(TEXT("CopyCacheRetryData: not the estimated size"), Target.EstimatedCompressedSize, (uint64)0);
	}

	// The mesh builder hands its outputs back through the build parameters, and builds without them too.
	{
		const FStaticMeshLODGroup& LODGroup = RunningPlatform->GetStaticMeshLODSettings().GetLODGroup(StaticMesh->GetLODGroup());

		FStaticMeshRenderData RenderData;
		// Outputs the build must overwrite: the cube has no reduced LOD, so the builder hands back the mesh's own maps, unmodified.
		FStaticMeshBuildOutputs BuildOutputs;
		BuildOutputs.SectionInfoMap.Set(5, 0, FMeshSectionInfo());
		BuildOutputs.bSectionInfoMapModified = true;
		FStaticMeshBuildParameters BuildParameters(StaticMesh, RunningPlatform, LODGroup);
		BuildParameters.BuildOutputs = &BuildOutputs;
		UTEST_TRUE(TEXT("BuildMesh with outputs succeeds"), GetEditorMeshBuilderProvider()->BuildMesh(RunningPlatform, RenderData, BuildParameters));
		UTEST_FALSE(TEXT("The build outputs were overwritten: no section info map change"), BuildOutputs.bSectionInfoMapModified);
		UTEST_FALSE(TEXT("The build outputs were overwritten: the placeholder entry is gone"), BuildOutputs.SectionInfoMap.IsValidSection(5, 0));
		UTEST_EQUAL(TEXT("The build outputs hold the mesh's section info map"), BuildOutputs.SectionInfoMap.GetSectionNumber(0), StaticMesh->GetSectionInfoMap().GetSectionNumber(0));

		FStaticMeshRenderData RenderDataWithoutOutputs;
		FStaticMeshBuildParameters BuildParametersWithoutOutputs(StaticMesh, RunningPlatform, LODGroup);
		UTEST_TRUE(TEXT("BuildMesh without outputs succeeds"), GetEditorMeshBuilderProvider()->BuildMesh(RunningPlatform, RenderDataWithoutOutputs, BuildParametersWithoutOutputs));
		UTEST_EQUAL(TEXT("Both builds have the same vertex count"), RenderDataWithoutOutputs.LODResources[0].GetNumVertices(), RenderData.LODResources[0].GetNumVertices());
	}

	return true;
}

namespace UE::Private::StaticMeshBuildEventsTest
{

// A component that draws the mesh in a preview scene, so the tests can see the scene proxy the mesh's edits drop and recreate.
struct FMeshInPreviewScene
{
	FPreviewScene PreviewScene{ FPreviewScene::ConstructionValues() };
	UStaticMeshComponent* Component = nullptr;

	explicit FMeshInPreviewScene(UStaticMesh* StaticMesh)
	{
		Component = NewObject<UStaticMeshComponent>(GetTransientPackage(), NAME_None, RF_Transient);
		Component->SetStaticMesh(StaticMesh);
		PreviewScene.AddComponent(Component, FTransform::Identity);
		Flush();
	}

	// Sends the render state updates the edit queued, then waits for the rendering thread.
	void Flush()
	{
		PreviewScene.GetWorld()->SendAllEndOfFrameUpdates();
		FlushRenderingCommands();
	}

	bool HasSceneProxy() const
	{
		return Component->IsRenderStateCreated() && Component->SceneProxy != nullptr;
	}

	// Whether a built mesh initializes its rendering resources and a component that draws it has a scene proxy: not under
	// -nullrhi, where nothing renders.
	static bool CanRender()
	{
		return FApp::CanEverRender();
	}
};

// Whether the mesh holds built, initialized render data with the given key, and the component draws it.
bool HasRebuiltRenderData(FAutomationTestBase& Test, const TCHAR* Step, UStaticMesh* StaticMesh, FMeshInPreviewScene& Scene, const FString& ExpectedKey)
{
	FStaticMeshCompilingManager::Get().FinishCompilation({ StaticMesh });
	Scene.Flush();

	bool bResult = true;
	bResult &= Test.TestFalse(*FString::Printf(TEXT("%s: the mesh is not left compiling"), Step), StaticMesh->IsCompiling());
	bResult &= Test.TestTrue(*FString::Printf(TEXT("%s: render data was built"), Step), HasBuiltRenderData(StaticMesh));
	bResult &= Test.TestEqual(*FString::Printf(TEXT("%s: the render data key"), Step), GetRenderDataKey(StaticMesh), ExpectedKey);
	bResult &= Test.TestEqual(*FString::Printf(TEXT("%s: the rendering resources are initialized where it can render"), Step), StaticMesh->AreRenderingResourcesInitialized(), FMeshInPreviewScene::CanRender());
	bResult &= Test.TestEqual(*FString::Printf(TEXT("%s: the component has a scene proxy where it can render"), Step), Scene.HasSceneProxy(), FMeshInPreviewScene::CanRender());
	return bResult;
}

// The render data key of a fresh build of a cube that Setup changes first, or empty if the build failed.
FString GetFreshBuildKey(TFunctionRef<void(UStaticMesh&)> Setup)
{
	UStaticMesh* FreshMesh = CreateCubeMesh();
	Setup(*FreshMesh);
	TArray<FText> Errors;
	FreshMesh->Build(/*bInSilent*/ true, &Errors);
	return HasBuiltRenderData(FreshMesh) ? GetRenderDataKey(FreshMesh) : FString();
}

} // namespace UE::Private::StaticMeshBuildEventsTest

/**
 * The editor edit functions that UStaticMesh forwards to the editor events partial. PreEditChange waits for the build,
 * releases the rendering resources and drops the scene proxies of the components that draw the mesh. PostEditChangeProperty
 * applies the change (the light map resolution is clamped, physical material masks reach the body setup), rebuilds the mesh,
 * so the components draw it again, and the owner sends one change notification.
 */
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FStaticMeshEditForwardsTest, "Editor.Meshes.StaticMesh.EditForwards", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FStaticMeshEditForwardsTest::RunTest(const FString& Parameters)
{
	using namespace UE::Private::StaticMeshBuildEventsTest;

	// The keys of fresh builds of each edit's result.
	const FString LightMapKey = GetFreshBuildKey([](UStaticMesh& Mesh) { Mesh.GetPartial<FStaticMeshEngineData>().SetLightMapResolution(4); });
	const FString MasksKey = GetFreshBuildKey([](UStaticMesh& Mesh) { Mesh.GetPartial<FStaticMeshEngineData>().SetLightMapResolution(4); Mesh.bSupportPhysicalMaterialMasks = true; });
	UTEST_FALSE(TEXT("Fresh builds: keys"), LightMapKey.IsEmpty() || MasksKey.IsEmpty());

	UStaticMesh* StaticMesh = CreateCubeMesh();
	TArray<FText> Errors;
	StaticMesh->Build(/*bInSilent*/ true, &Errors);
	UTEST_TRUE(TEXT("Render data was built"), HasBuiltRenderData(StaticMesh));

	FMeshInPreviewScene Scene(StaticMesh);
	UTEST_EQUAL(TEXT("The component has a scene proxy where it can render"), Scene.HasSceneProxy(), FMeshInPreviewScene::CanRender());

	int32 NumMeshChanged = 0;
	StaticMesh->GetOnMeshChanged().AddLambda([&NumMeshChanged]() { ++NumMeshChanged; });

	// The light map resolution: a negative value is clamped to 0.
	{
		FProperty* LightMapResolution = FindFProperty<FProperty>(UStaticMesh::StaticClass(), FStaticMeshEngineData::GetLightMapResolutionName());
		UTEST_NOT_NULL(TEXT("The light map resolution is a property of UStaticMesh"), LightMapResolution);

		StaticMesh->PreEditChange(LightMapResolution);
		UTEST_FALSE(TEXT("PreEditChange: the rendering resources are released"), StaticMesh->AreRenderingResourcesInitialized());
		UTEST_FALSE(TEXT("PreEditChange: the component has no scene proxy"), Scene.HasSceneProxy());

		StaticMesh->GetPartial<FStaticMeshEngineData>().SetLightMapResolution(-4);
		FPropertyChangedEvent PropertyChangedEvent(LightMapResolution);
		StaticMesh->PostEditChangeProperty(PropertyChangedEvent);
		UTEST_TRUE(TEXT("Light map resolution: rebuilt"), HasRebuiltRenderData(*this, TEXT("Light map resolution"), StaticMesh, Scene, LightMapKey));
		// The edit clamps it to 0, then the rebuild's light map restrictions raise it to their minimum.
		UTEST_EQUAL(TEXT("The light map resolution is clamped, then raised to the light map minimum"), StaticMesh->GetPartial<FStaticMeshEngineData>().GetLightMapResolution(), 4);
		UTEST_EQUAL(TEXT("One change notification"), NumMeshChanged, 1);
	}

	// Physical material masks: the body setup keeps the UV and face remap data for them.
	{
		FProperty* SupportPhysicalMaterialMasks = FindFProperty<FProperty>(UStaticMesh::StaticClass(), GET_MEMBER_NAME_CHECKED(UStaticMesh, bSupportPhysicalMaterialMasks));
		UTEST_NOT_NULL(TEXT("bSupportPhysicalMaterialMasks is a property of UStaticMesh"), SupportPhysicalMaterialMasks);
		UTEST_NOT_NULL(TEXT("Body setup"), StaticMesh->GetPartial<FStaticMeshEngineData>().GetBodySetup());
		UTEST_FALSE(TEXT("The body setup starts without the remap data"), StaticMesh->GetPartial<FStaticMeshEngineData>().GetBodySetup()->bSupportUVsAndFaceRemap);

		StaticMesh->PreEditChange(SupportPhysicalMaterialMasks);
		StaticMesh->bSupportPhysicalMaterialMasks = true;
		FPropertyChangedEvent PropertyChangedEvent(SupportPhysicalMaterialMasks);
		StaticMesh->PostEditChangeProperty(PropertyChangedEvent);
		UTEST_TRUE(TEXT("Physical material masks: rebuilt"), HasRebuiltRenderData(*this, TEXT("Physical material masks"), StaticMesh, Scene, MasksKey));
		UTEST_TRUE(TEXT("The body setup keeps the remap data"), StaticMesh->GetPartial<FStaticMeshEngineData>().GetBodySetup()->bSupportUVsAndFaceRemap);
		UTEST_EQUAL(TEXT("A second change notification"), NumMeshChanged, 2);
	}

	return true;
}

/**
 * Editing a mesh property in a transaction, then undoing and redoing it. PreEditChange runs before the owner's Modify records
 * the mesh, PostEditChangeProperty rebuilds it, and undo and redo go through the same pair. After each step the property has
 * the step's value, the render data is rebuilt with the key of a fresh build of that value, the rendering resources are
 * initialized, and the component that draws the mesh has a scene proxy again where it can render (not under -nullrhi).
 */
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FStaticMeshEditUndoRedoTest, "Editor.Meshes.StaticMesh.EditUndoRedo", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FStaticMeshEditUndoRedoTest::RunTest(const FString& Parameters)
{
	using namespace UE::Private::StaticMeshBuildEventsTest;

	UTEST_NOT_NULL(TEXT("The editor"), GEditor);
	FProperty* LightMapResolution = FindFProperty<FProperty>(UStaticMesh::StaticClass(), FStaticMeshEngineData::GetLightMapResolutionName());
	UTEST_NOT_NULL(TEXT("The light map resolution is a property of UStaticMesh"), LightMapResolution);

	// The keys of fresh builds of the initial and the edited value.
	const int32 InitialResolution = 64;
	const int32 EditedResolution = 128;
	const FString InitialKey = GetFreshBuildKey([InitialResolution](UStaticMesh& Mesh) { Mesh.GetPartial<FStaticMeshEngineData>().SetLightMapResolution(InitialResolution); });
	const FString EditedKey = GetFreshBuildKey([EditedResolution](UStaticMesh& Mesh) { Mesh.GetPartial<FStaticMeshEngineData>().SetLightMapResolution(EditedResolution); });
	UTEST_FALSE(TEXT("Fresh builds: keys"), InitialKey.IsEmpty() || EditedKey.IsEmpty());

	// Only transactional objects outside the transient flag are recorded.
	UStaticMesh* StaticMesh = CreateCubeMesh();
	StaticMesh->ClearFlags(RF_Transient);
	StaticMesh->SetFlags(RF_Transactional);
	ON_SCOPE_EXIT{ StaticMesh->ClearFlags(RF_Transactional); StaticMesh->SetFlags(RF_Transient); };
	StaticMesh->GetPartial<FStaticMeshEngineData>().SetLightMapResolution(InitialResolution);
	TArray<FText> Errors;
	StaticMesh->Build(/*bInSilent*/ true, &Errors);

	FMeshInPreviewScene Scene(StaticMesh);
	UTEST_TRUE(TEXT("Initial"), HasRebuiltRenderData(*this, TEXT("Initial"), StaticMesh, Scene, InitialKey));

	// The edit, with an asynchronous build still pending. When the transaction records the mesh, the build has finished and the
	// rendering resources are released: the partials ran before the owner's Modify.
	{
		StaticMesh->Build(/*bInSilent*/ true);
		if (!StaticMesh->IsCompiling())
		{
			AddInfo(TEXT("The build finished without compiling asynchronously; the stall for a pending build is not exercised"));
		}

		bool bModified = false;
		bool bCompilingAtModify = false;
		bool bResourcesInitializedAtModify = false;
		bool bSceneProxyAtModify = false;
		const FDelegateHandle ModifiedHandle = FCoreUObjectDelegates::OnObjectModified.AddLambda([&](UObject* Object)
		{
			if (Object == StaticMesh && !bModified)
			{
				bModified = true;
				bCompilingAtModify = StaticMesh->IsCompiling();
				bResourcesInitializedAtModify = StaticMesh->AreRenderingResourcesInitialized();
				bSceneProxyAtModify = Scene.HasSceneProxy();
			}
		});
		ON_SCOPE_EXIT{ FCoreUObjectDelegates::OnObjectModified.Remove(ModifiedHandle); };

		FScopedTransaction Transaction(NSLOCTEXT("StaticMeshBuildEventsTest", "EditLightMapResolution", "Edit Light Map Resolution"));
		StaticMesh->PreEditChange(LightMapResolution);
		UTEST_TRUE(TEXT("Edit: PreEditChange modified the mesh"), bModified);
		UTEST_FALSE(TEXT("Edit: the build finished before Modify"), bCompilingAtModify);
		UTEST_FALSE(TEXT("Edit: the rendering resources were released before Modify"), bResourcesInitializedAtModify);
		UTEST_FALSE(TEXT("Edit: the scene proxy was dropped before Modify"), bSceneProxyAtModify);
		UTEST_FALSE(TEXT("Edit: PreEditChange released the rendering resources"), StaticMesh->AreRenderingResourcesInitialized());
		UTEST_FALSE(TEXT("Edit: PreEditChange dropped the scene proxy"), Scene.HasSceneProxy());
		StaticMesh->GetPartial<FStaticMeshEngineData>().SetLightMapResolution(EditedResolution);
		FPropertyChangedEvent PropertyChangedEvent(LightMapResolution);
		StaticMesh->PostEditChangeProperty(PropertyChangedEvent);
	}
	UTEST_TRUE(TEXT("Edit"), HasRebuiltRenderData(*this, TEXT("Edit"), StaticMesh, Scene, EditedKey));
	UTEST_EQUAL(TEXT("Edit: the edited value"), StaticMesh->GetPartial<FStaticMeshEngineData>().GetLightMapResolution(), EditedResolution);

	// Undo.
	UTEST_TRUE(TEXT("Undo"), GEditor->UndoTransaction());
	UTEST_TRUE(TEXT("Undo"), HasRebuiltRenderData(*this, TEXT("Undo"), StaticMesh, Scene, InitialKey));
	UTEST_EQUAL(TEXT("Undo: the initial value"), StaticMesh->GetPartial<FStaticMeshEngineData>().GetLightMapResolution(), InitialResolution);

	// Redo.
	UTEST_TRUE(TEXT("Redo"), GEditor->RedoTransaction());
	UTEST_TRUE(TEXT("Redo"), HasRebuiltRenderData(*this, TEXT("Redo"), StaticMesh, Scene, EditedKey));
	UTEST_EQUAL(TEXT("Redo: the edited value"), StaticMesh->GetPartial<FStaticMeshEngineData>().GetLightMapResolution(), EditedResolution);

	return true;
}

/**
 * The asset registry tags of a mesh: the owner's, then the collision, distance field and compressed size tags of the Engine
 * partial. While the mesh compiles only the Nanite and import tags are there.
 */
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FStaticMeshAssetRegistryTagsTest, "Editor.Meshes.StaticMesh.AssetRegistryTags", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FStaticMeshAssetRegistryTagsTest::RunTest(const FString& Parameters)
{
	using namespace UE::Private::StaticMeshBuildEventsTest;

	auto GetTags = [](const UStaticMesh* StaticMesh)
	{
		FAssetRegistryTagsContextData ContextData(StaticMesh);
		StaticMesh->GetAssetRegistryTags(FAssetRegistryTagsContext(ContextData));
		return MoveTemp(ContextData.Tags);
	};
	// The names sorted and joined, so a failure prints both lists.
	auto SortedNames = [](TArray<FName> Names)
	{
		Names.Sort(FNameLexicalLess());
		return FString::JoinBy(Names, TEXT(", "), [](FName Name) { return Name.ToString(); });
	};
	auto GetTagNames = [&SortedNames](const TMap<FName, UObject::FAssetRegistryTag>& Tags)
	{
		TArray<FName> Names;
		Tags.GetKeys(Names);
		return SortedNames(MoveTemp(Names));
	};

	TArray<FName> CompilingTagNames = { TEXT("NaniteEnabled"), TEXT("NaniteFallbackPercent") };
	UStaticMesh* StaticMesh = CreateCubeMesh();
	if (StaticMesh->GetPartial<FStaticMeshEngineData>().GetAssetImportData())
	{
		CompilingTagNames.Add(UObject::SourceFileTagName());
	}

	// While the mesh compiles.
	StaticMesh->Build(/*bInSilent*/ true);
	if (StaticMesh->IsCompiling())
	{
		UTEST_EQUAL(TEXT("Compiling: the Nanite and import tags"), GetTagNames(GetTags(StaticMesh)), SortedNames(CompilingTagNames));
	}
	else
	{
		AddInfo(TEXT("The build finished without compiling asynchronously; the compiling tags are not checked"));
	}
	FStaticMeshCompilingManager::Get().FinishCompilation({ StaticMesh });
	FinishDistanceFieldAndMeshCardWork(StaticMesh);
	UTEST_TRUE(TEXT("Render data was built"), HasBuiltRenderData(StaticMesh));

	// The built mesh: every tag.
	const TMap<FName, UObject::FAssetRegistryTag> Tags = GetTags(StaticMesh);
	TArray<FName> BuiltTagNames = CompilingTagNames;
	BuiltTagNames.Append({
		TEXT("NaniteTriangles"), TEXT("NaniteVertices"), TEXT("Triangles"), TEXT("Vertices"), TEXT("UVChannels"), TEXT("Materials"),
		UStaticMesh::GetStaticMaterialsName(), TEXT("ApproxSize"), TEXT("LODs"), TEXT("MinLOD"), TEXT("QualityLevelMinLOD"),
		TEXT("SectionsWithCollision"), TEXT("HasHiResMesh"), TEXT("BuildRequiredMemoryEstimate"),
		TEXT("CollisionPrims"), TEXT("DefaultCollision"), TEXT("CollisionComplexity"), TEXT("DistanceFieldSize"),
		TEXT("EstTotalCompressedSize"), TEXT("EstNaniteCompressedSize"), TEXT("PhysicsSize"),
		// The searchable properties, which UObject adds.
		TEXT("LODGroup"), TEXT("NeverStream") });
	UTEST_EQUAL(TEXT("Built: every tag"), GetTagNames(Tags), SortedNames(BuiltTagNames));

	// The Engine partial's tags: their values and types.
	UBodySetup* BodySetup = StaticMesh->GetPartial<FStaticMeshEngineData>().GetBodySetup();
	UTEST_NOT_NULL(TEXT("Body setup"), BodySetup);
	FResourceSizeEx PhysicsSize(EResourceSizeMode::EstimatedTotal);
	BodySetup->GetResourceSizeEx(PhysicsSize);
	int32 DistanceFieldSize = 0;
	if (const FDistanceFieldVolumeData* DistanceFieldData = StaticMesh->GetRenderData()->LODResources[0].DistanceFieldData)
	{
		DistanceFieldSize = DistanceFieldData->GetResourceSizeBytes() + DistanceFieldData->StreamableMips.GetBulkDataSize();
	}
	const FStaticMeshDerivedData& Events = StaticMesh->GetPartial<FStaticMeshDerivedData>();
	UTEST_TRUE(TEXT("The build estimated a compressed size"), Events.GetEstimatedCompressedSize() > 0);

	struct FExpectedTag
	{
		const TCHAR* Name;
		FString Value;
		UObject::FAssetRegistryTag::ETagType Type;
		uint32 DisplayFlags;
	};
	const FExpectedTag ExpectedTags[] =
	{
		{ TEXT("CollisionPrims"), FString::FromInt(BodySetup->AggGeom.GetElementCount()), UObject::FAssetRegistryTag::TT_Numerical, UObject::FAssetRegistryTag::TD_None },
		{ TEXT("DefaultCollision"), BodySetup->DefaultInstance.GetCollisionProfileName().ToString(), UObject::FAssetRegistryTag::TT_Alphabetical, UObject::FAssetRegistryTag::TD_None },
		{ TEXT("CollisionComplexity"), LexToString((ECollisionTraceFlag)BodySetup->GetCollisionTraceFlag()), UObject::FAssetRegistryTag::TT_Alphabetical, UObject::FAssetRegistryTag::TD_None },
		{ TEXT("DistanceFieldSize"), FString::FromInt(DistanceFieldSize), UObject::FAssetRegistryTag::TT_Numerical, UObject::FAssetRegistryTag::TD_Memory },
		{ TEXT("EstTotalCompressedSize"), FString::Printf(TEXT("%llu"), (uint64)(int32)Events.GetEstimatedCompressedSize()), UObject::FAssetRegistryTag::TT_Numerical, UObject::FAssetRegistryTag::TD_Memory },
		{ TEXT("EstNaniteCompressedSize"), FString::Printf(TEXT("%llu"), (uint64)(int32)Events.GetEstimatedNaniteCompressedSize()), UObject::FAssetRegistryTag::TT_Numerical, UObject::FAssetRegistryTag::TD_Memory },
		{ TEXT("PhysicsSize"), FString::Printf(TEXT("%llu"), PhysicsSize.GetTotalMemoryBytes()), UObject::FAssetRegistryTag::TT_Numerical, UObject::FAssetRegistryTag::TD_Memory },
	};
	for (const FExpectedTag& Expected : ExpectedTags)
	{
		const UObject::FAssetRegistryTag* Tag = Tags.Find(Expected.Name);
		UTEST_NOT_NULL(*FString::Printf(TEXT("%s: present"), Expected.Name), Tag);
		UTEST_EQUAL(*FString::Printf(TEXT("%s: value"), Expected.Name), Tag->Value, Expected.Value);
		UTEST_EQUAL(*FString::Printf(TEXT("%s: type"), Expected.Name), (int32)Tag->Type, (int32)Expected.Type);
		UTEST_EQUAL(*FString::Printf(TEXT("%s: display flags"), Expected.Name), Tag->DisplayFlags, Expected.DisplayFlags);
	}

	return true;
}

/**
 * IsReadyForFinishDestroy, which UStaticMesh forwards to the editor events partial before its own checks: with no async
 * build left, the partial drops the running render data's build data and reports ready.
 */
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FStaticMeshFinishDestroyForwardsTest, "Editor.Meshes.StaticMesh.FinishDestroyForwards", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FStaticMeshFinishDestroyForwardsTest::RunTest(const FString& Parameters)
{
	using namespace UE::Private::StaticMeshBuildEventsTest;

	UStaticMesh* StaticMesh = CreateCubeMesh();
	TArray<FText> Errors;
	StaticMesh->Build(/*bInSilent*/ true, &Errors);
	UTEST_TRUE(TEXT("Render data was built"), HasBuiltRenderData(StaticMesh));

	FinishDistanceFieldAndMeshCardWork(StaticMesh);
	StaticMesh->ReleaseResources();
	FlushRenderingCommands();

	UTEST_TRUE(TEXT("Ready for FinishDestroy"), StaticMesh->IsReadyForFinishDestroy());
	const FStaticMeshDerivedData& Events = StaticMesh->GetPartial<FStaticMeshDerivedData>();
	UTEST_TRUE(TEXT("The running render data's build data was dropped: no key"), Events.GetRenderDataDerivedDataKey().IsEmpty());
	UTEST_EQUAL(TEXT("The running render data's build data was dropped: no estimated size"), Events.GetEstimatedCompressedSize(), (uint64)0);
	UTEST_NOT_NULL(TEXT("The render data stays with the mesh until it is destroyed"), StaticMesh->GetRenderData());

	return true;
}

/**
 * PostInitProperties, which runs the owner's then the editor events partial's: the class default object, whose partial
 * initialized the derived data versions on the game thread, has no import data, and a new mesh has the owner's import data
 * and nothing the partial would add.
 */
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FStaticMeshPostInitPropertiesTest, "Editor.Meshes.StaticMesh.PostInitProperties", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FStaticMeshPostInitPropertiesTest::RunTest(const FString& Parameters)
{
	using namespace UE::Private::StaticMeshBuildEventsTest;

	UTEST_NULL(TEXT("The class default object has no import data"), GetDefault<UStaticMesh>()->GetPartial<FStaticMeshEngineData>().GetAssetImportData());

	UStaticMesh* StaticMesh = NewObject<UStaticMesh>(GetTransientPackage(), NAME_None, RF_Transient);
	UTEST_NOT_NULL(TEXT("A new mesh has import data"), StaticMesh->GetPartial<FStaticMeshEngineData>().GetAssetImportData());
	UTEST_TRUE(TEXT("A new mesh has no render data key yet"), GetRenderDataKey(StaticMesh).IsEmpty());

	return true;
}

namespace UE::Private::StaticMeshBuildEventsTest
{

// Counts the handoff to the shared compiler independently of the per-mesh build steps.
struct FRecordingBuildHost final : IStaticMeshBuildHost
{
	IStaticMeshBuildHost& Inner;
	const UStaticMesh* Watched;
	std::atomic<int32> NumPostLoads = 0;
	std::atomic<int32> NumTransactions = 0;

	explicit FRecordingBuildHost(const UStaticMesh* InWatched)
		: Inner(IStaticMeshBuildHost::Get())
		, Watched(InWatched)
	{
		FAssetCompilingManager::Get().FinishAllCompilation();
		IStaticMeshBuildHost::Set(this);
	}

	~FRecordingBuildHost()
	{
		FAssetCompilingManager::Get().FinishAllCompilation();
		IStaticMeshBuildHost::Set(&Inner);
	}

	virtual bool TryStartAsyncPostLoad(UStaticMesh& Mesh, TUniquePtr<FStaticMeshPostLoadContext>& Context) override
	{
		if (&Mesh == Watched)
		{
			++NumPostLoads;
		}
		return Inner.TryStartAsyncPostLoad(Mesh, Context);
	}

	virtual void FinishCompilation(UStaticMesh& Mesh, bool bIncludeDependentMeshes) override
	{
		Inner.FinishCompilation(Mesh, bIncludeDependentMeshes);
	}

	virtual void MarkAsCanceled(UE::Tasks::FCancellationToken& Token) override
	{
		Inner.MarkAsCanceled(Token);
	}

	virtual void ShowNaniteAssembliesDisabledWarning() override
	{
		Inner.ShowNaniteAssembliesDisabledWarning();
	}

	virtual TUniquePtr<ITransaction> BeginTransaction(const FText& Description) override
	{
		++NumTransactions;
		return Inner.BeginTransaction(Description);
	}
};

} // namespace UE::Private::StaticMeshBuildEventsTest

/**
 * Replacing the global services leaves the per-mesh build and its cached data attached to the mesh.
 */
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FStaticMeshBuildHostCallsTest, "Editor.Meshes.StaticMesh.BuildHostCalls", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FStaticMeshBuildHostCallsTest::RunTest(const FString& Parameters)
{
	using namespace UE::Private::StaticMeshBuildEventsTest;

	UStaticMesh* StaticMesh = CreateCubeMesh();
	const FString NaniteKey = GetFreshBuildKey([](UStaticMesh& Mesh) { Mesh.GetNaniteSettings().bEnabled = true; });
	UTEST_FALSE(TEXT("A fresh Nanite mesh builds"), NaniteKey.IsEmpty());
	TArray<FText> Errors;
	StaticMesh->Build(/*bInSilent*/ true, &Errors);
	UTEST_TRUE(TEXT("Render data was built"), HasBuiltRenderData(StaticMesh));
	UTEST_NOT_EQUAL(TEXT("The mesh starts without the Nanite key"), GetRenderDataKey(StaticMesh), NaniteKey);
	StaticMesh->GetNaniteSettings().bEnabled = true;

	FRecordingBuildHost Host(StaticMesh);
	UTEST_TRUE(TEXT("The service host is installed"), &IStaticMeshBuildHost::Get() == &Host);
	IStaticMeshBuildEditorEvents& Events = IStaticMeshBuildEditorEvents::Get(StaticMesh);
	UTEST_TRUE(TEXT("The mesh dispatches to its own partial"), &Events == &StaticMesh->GetPartial<FStaticMeshBuildEvents>());
	const UStaticMesh* ConstMesh = StaticMesh;
	UTEST_TRUE(TEXT("Const access uses the same partial"), &IStaticMeshBuildEditorEvents::Get(ConstMesh) == &Events);
	UTEST_TRUE(TEXT("Two meshes have different build state"), &Events != &IStaticMeshBuildEditorEvents::Get(CreateCubeMesh()));

	StaticMesh->SetFlags(RF_NeedPostLoad);
	StaticMesh->ConditionalPostLoad();
	IStaticMeshBuildHost::Get().FinishCompilation(*StaticMesh);
	UTEST_EQUAL(TEXT("PostLoad attempts to start async work once"), Host.NumPostLoads.load(), 1);
	UTEST_FALSE(TEXT("No outstanding compilation"), StaticMesh->IsCompiling());
	UTEST_TRUE(TEXT("PostLoad left the mesh built"), HasBuiltRenderData(StaticMesh));
	UTEST_EQUAL(TEXT("PostLoad rebuilt the stale render data"), GetRenderDataKey(StaticMesh), NaniteKey);

	UTEST_TRUE(TEXT("The mesh has Nanite data"), StaticMesh->HasValidNaniteData());
	UTEST_NOT_NULL(TEXT("The derived data partial owns the running build data"), StaticMesh->GetPartial<FStaticMeshDerivedData>().FindBuildData(*StaticMesh->GetRenderData()));
	const bool bHasFallback = StaticMesh->HasNaniteFallbackMesh(GMaxRHIShaderPlatform);
	UTEST_EQUAL(TEXT("HasNaniteFallbackMesh: the answer of the render data with its build data"), bHasFallback,
		UE::StaticMesh::FRenderDataEngine::HasNaniteFallbackMesh(*StaticMesh->GetRenderData(), GMaxRHIShaderPlatform, StaticMesh->GetPartial<FStaticMeshDerivedData>().FindBuildData(*StaticMesh->GetRenderData())));

	const ITargetPlatform* RunningPlatform = GetTargetPlatformManagerRef().GetRunningTargetPlatform();
	FStaticMeshRenderData& RunningRenderData = UStaticMesh::GetPlatformStaticMeshRenderData(StaticMesh, RunningPlatform);
	UTEST_TRUE(TEXT("GetPlatformStaticMeshRenderData: the render data has LODs"), RunningRenderData.LODResources.Num() > 0);
	UTEST_TRUE(TEXT("GetPlatformStaticMeshRenderData: a second request returns the same render data"), &UStaticMesh::GetPlatformStaticMeshRenderData(StaticMesh, RunningPlatform) == &RunningRenderData);

	StaticMesh->SetMaterial(INDEX_NONE, nullptr);
	UTEST_EQUAL(TEXT("Invalid slot opens no transaction"), Host.NumTransactions.load(), 0);
	StaticMesh->SetMaterial(0, StaticMesh->GetStaticMaterials()[0].MaterialInterface);
	UTEST_EQUAL(TEXT("Valid material edit opens one transaction"), Host.NumTransactions.load(), 1);
	Host.FinishCompilation(*StaticMesh, true);

	// SetRenderData drops the build data before it replaces the render data, so the old render data's build data is gone.
	FinishDistanceFieldAndMeshCardWork(StaticMesh);
	StaticMesh->ReleaseResources();
	FlushRenderingCommands();
	StaticMesh->SetRenderData(MakeUnique<FStaticMeshRenderData>());
	UTEST_TRUE(TEXT("SetRenderData: the build data was dropped"), GetRenderDataKey(StaticMesh).IsEmpty());

	// Rebuilding from a description must not reuse the old render data.
	const FMeshDescription* SourceDescription = StaticMesh->GetPartial<FStaticMeshEditorData>().GetMeshDescription(0);
	UTEST_NOT_NULL(TEXT("The mesh has a mesh description"), SourceDescription);
	const FMeshDescription Description = *SourceDescription;
	UStaticMesh::FBuildMeshDescriptionsParams Params;
	Params.bMarkPackageDirty = false;
	Params.bFastBuild = true;
	UTEST_TRUE(TEXT("BuildFromMeshDescriptions: the mesh builds"), StaticMesh->BuildFromMeshDescriptions({ &Description }, Params));
	// Fast builds supply the geometry directly, without creating an editor DDC key.
	UTEST_NOT_NULL(TEXT("The description supplied new render data"), StaticMesh->GetRenderData());
	UTEST_EQUAL(TEXT("One description supplied one LOD"), StaticMesh->GetRenderData()->LODResources.Num(), 1);
	UTEST_TRUE(TEXT("The new LOD contains vertices"), StaticMesh->GetRenderData()->LODResources[0].GetNumVertices() > 0);
	UTEST_TRUE(TEXT("Fast build never reuses the old key"), GetRenderDataKey(StaticMesh).IsEmpty());

	return true;
}

/**
 * Absence of the editor services and absence of the build partial are independent.
 */
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FStaticMeshDefaultBuildHostTest, "Editor.Meshes.StaticMesh.DefaultBuildHost", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FStaticMeshDefaultBuildHostTest::RunTest(const FString& Parameters)
{
	using namespace UE::Private::StaticMeshBuildEventsTest;

	UStaticMesh* StaticMesh = CreateCubeMesh();
	StaticMesh->GetNaniteSettings().bEnabled = true;
	TArray<FText> Errors;
	StaticMesh->Build(/*bInSilent*/ true, &Errors);
	UTEST_TRUE(TEXT("Render data was built"), HasBuiltRenderData(StaticMesh));

	IStaticMeshBuildHost& EngineHost = IStaticMeshBuildHost::Get();
	IStaticMeshDerivedDataEvents& DerivedDataEvents = IStaticMeshDerivedDataEvents::Get(StaticMesh);
	FStaticMeshRenderData& Data = *StaticMesh->GetRenderData();
	const FStaticMeshRenderDataBuildData* BuildData = DerivedDataEvents.FindBuildData(Data);
	UTEST_NOT_NULL(TEXT("The mesh has build data"), BuildData);
	FAssetCompilingManager::Get().FinishAllCompilation();
	IStaticMeshBuildHost::Set(nullptr);
	ON_SCOPE_EXIT
	{
		FAssetCompilingManager::Get().FinishAllCompilation();
		IStaticMeshBuildHost::Set(&EngineHost);
	};
	IStaticMeshBuildHost& DefaultHost = IStaticMeshBuildHost::Get();
	UTEST_TRUE(TEXT("Null restores the default host"), &DefaultHost != &EngineHost);
	UTEST_TRUE(TEXT("Removing the host leaves the derived data partial intact"), DerivedDataEvents.FindBuildData(Data) == BuildData);
	TUniquePtr<FStaticMeshPostLoadContext> Context = MakeUnique<FStaticMeshPostLoadContext>();
	UTEST_FALSE(TEXT("No compiler starts without a host"), DefaultHost.TryStartAsyncPostLoad(*StaticMesh, Context));
	UTEST_TRUE(TEXT("Synchronous post load retains its context"), Context.IsValid());
	DefaultHost.MarkAsCanceled(Context->CancellationToken);
	UTEST_FALSE(TEXT("No compiler to cancel"), Context->CancellationToken.IsCanceled());
	DefaultHost.FinishCompilation(*StaticMesh);
	DefaultHost.ShowNaniteAssembliesDisabledWarning();
	UTEST_FALSE(TEXT("No editor transaction"), DefaultHost.BeginTransaction(FText::GetEmpty()).IsValid());
	UStaticMesh* WithoutHost = CreateCubeMesh();
	WithoutHost->Build(/*bInSilent*/ true);
	UTEST_FALSE(TEXT("Build without an error array must still finish synchronously without a host"), WithoutHost->IsCompiling());
	UTEST_TRUE(TEXT("Build completed without a host"), HasBuiltRenderData(WithoutHost));

	// Without an owner, no build partial is available even in the editor.
	IStaticMeshBuildEditorEvents& Defaults = IStaticMeshBuildEditorEvents::Get(static_cast<UStaticMesh*>(nullptr));
	UTEST_NULL(TEXT("No build data without the partial"), IStaticMeshDerivedDataEvents::Get(static_cast<UStaticMesh*>(nullptr)).FindBuildData(Data));
	UTEST_NULL(TEXT("Use the running render data"), IStaticMeshDerivedDataEvents::Get(static_cast<UStaticMesh*>(nullptr)).BuildPlatformRenderData(GetTargetPlatformManagerRef().GetRunningTargetPlatform()));
	UTEST_TRUE(TEXT("The mesh has Nanite data"), StaticMesh->HasValidNaniteData());
	UTEST_EQUAL(TEXT("No build data to emulate a fallback from"), Defaults.HasNaniteFallbackMesh(Data, GMaxRHIShaderPlatform),
		UE::StaticMesh::FRenderDataEngine::HasNaniteFallbackMesh(Data, GMaxRHIShaderPlatform, nullptr));
	Defaults.BeginPostLoad(*Context);
	UTEST_TRUE(TEXT("The default partial never cancels post load"), Defaults.ExecutePostLoad(*Context));
	Defaults.FinishExecutePostLoad(*Context);
	Defaults.CancelDistanceFieldAndCardBuilds();
	UTEST_FALSE(TEXT("The default has no distance field or card build"), Defaults.HasOutstandingDistanceFieldOrCardBuilds());
	Defaults.BeginDistanceFieldAndCardBuilds(Data, GetTargetPlatformManagerRef().GetRunningTargetPlatform());
	UTEST_TRUE(TEXT("The default build leaves the render data"), HasBuiltRenderData(StaticMesh));

	IStaticMeshBuildHost::Set(&EngineHost);
	UTEST_TRUE(TEXT("Restores the registered host"), &IStaticMeshBuildHost::Get() == &EngineHost);
	EngineHost.MarkAsCanceled(Context->CancellationToken);
	UTEST_EQUAL(TEXT("Cancellation follows the compiling manager"), Context->CancellationToken.IsCanceled(), FStaticMeshCompilingManager::Get().IsAsyncCompilationCancelable());
	return true;
}

/**
 * UStaticMesh's build entry points reach the build partial through IStaticMeshBuildEditorEvents, and the Nanite streaming key comes
 * from the derived data partial through IStaticMeshDerivedDataEvents. The interfaces' defaults, which a mesh without the partials
 * gets, build nothing and give no key.
 */
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FStaticMeshBuildDispatchTest, "Editor.Meshes.StaticMesh.BuildDispatch", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FStaticMeshBuildDispatchTest::RunTest(const FString& Parameters)
{
	using namespace UE::Private::StaticMeshBuildEventsTest;

	UStaticMesh* StaticMesh = CreateCubeMesh();
	StaticMesh->GetNaniteSettings().bEnabled = true;
	TArray<FText> Errors;
	StaticMesh->Build(/*bInSilent*/ true, &Errors);
	UTEST_TRUE(TEXT("Render data was built"), HasBuiltRenderData(StaticMesh));
	UTEST_TRUE(TEXT("The mesh has Nanite data"), StaticMesh->HasValidNaniteData());

	// The derived data partial gives the key and raw hash its build data holds for the render data.
	UTEST_TRUE(TEXT("The mesh dispatches to its build partial"), &IStaticMeshBuildEditorEvents::Get(StaticMesh) == &StaticMesh->GetPartial<FStaticMeshBuildEvents>());
	const IStaticMeshDerivedDataEvents& Events = IStaticMeshDerivedDataEvents::Get(StaticMesh);
	UTEST_TRUE(TEXT("The mesh dispatches to its derived data partial"), &Events == &StaticMesh->GetPartial<FStaticMeshDerivedData>());
	const FStaticMeshRenderData& RenderData = *StaticMesh->GetRenderData();
	const FStaticMeshRenderDataBuildData* BuildData = Events.FindBuildData(RenderData);
	UTEST_NOT_NULL(TEXT("The render data has build data"), BuildData);
	// A build that keeps its streaming data in the mesh leaves the key empty, so set what caching the streaming data
	// through the derived data cache writes into the build data, and check that the getter gives exactly that.
	FStaticMeshNaniteEditorData& EditorData = const_cast<FStaticMeshRenderDataBuildData*>(BuildData)->NaniteBuildData->EditorData;
	const FIoHash TestRawHash = FIoHash::HashBuffer("BuildDispatchTest", 17);
	const UE::DerivedData::FCacheKey TestKey{ UE::DerivedData::FCacheBucket(TEXT("BuildDispatchTest")), TestRawHash };
	EditorData.DDCKey = UE::DerivedData::FCacheKeyProxy(TestKey);
	EditorData.DDCRawHash = TestRawHash;
	UE::DerivedData::FCacheKeyProxy Key;
	FIoHash RawHash;
	UTEST_TRUE(TEXT("The partial has a streaming key for its render data"), Events.GetNaniteStreamingDDCKey(RenderData, Key, RawHash));
	UTEST_TRUE(TEXT("The key is the one of the build data"), *Key.AsCacheKey() == TestKey);
	UTEST_EQUAL(TEXT("The raw hash is the one of the build data"), RawHash, TestRawHash);

	// A render data the mesh doesn't hold has no key.
	FStaticMeshRenderData OtherRenderData;
	UE::DerivedData::FCacheKeyProxy OtherKey;
	FIoHash OtherRawHash;
	UTEST_FALSE(TEXT("No key for a render data the mesh doesn't hold"), Events.GetNaniteStreamingDDCKey(OtherRenderData, OtherKey, OtherRawHash));

	// The defaults: no key, and a build that builds nothing and leaves the render data.
	IStaticMeshBuildEditorEvents& Defaults = IStaticMeshBuildEditorEvents::Get(static_cast<UStaticMesh*>(nullptr));
	UTEST_FALSE(TEXT("The defaults have no streaming key"), IStaticMeshDerivedDataEvents::Get(static_cast<UStaticMesh*>(nullptr)).GetNaniteStreamingDDCKey(RenderData, OtherKey, OtherRawHash));
	Defaults.BeginBuild(nullptr);
	UTEST_FALSE(TEXT("The default build doesn't change the render data"), Defaults.ExecuteBuild(UStaticMesh::FBuildParameters()));
	Defaults.FinishBuild({}, /*bHasRenderDataChanged*/ false, /*bShouldComputeExtendedBounds*/ true);
	UTEST_TRUE(TEXT("The default steps leave the render data"), HasBuiltRenderData(StaticMesh));

	UStaticMesh* Unbuilt = CreateCubeMesh();
	FBuildNotificationCounter Counter;
	Counter.Watch(Unbuilt);
	int32 NumReported = 0;
	Defaults.BatchBuild({}, UStaticMesh::FBuildParameters(), [&NumReported](UStaticMesh*) { ++NumReported; return true; });
	AddExpectedMessage(TEXT("This target has no static mesh build: 1 static meshes were not built."), ELogVerbosity::Warning, EAutomationExpectedMessageFlags::Contains, 1, /*IsRegex*/ false);
	Defaults.BatchBuild({ Unbuilt }, UStaticMesh::FBuildParameters(), [&NumReported](UStaticMesh*) { ++NumReported; return true; });
	UTEST_EQUAL(TEXT("The default batch reports no mesh"), NumReported, 0);
	UTEST_EQUAL(TEXT("The default batch starts no build"), Counter.NumPreBuild, 0);
	UTEST_FALSE(TEXT("The default batch builds nothing"), HasBuiltRenderData(Unbuilt));
	return true;
}

/**
 * A cook's PlatformCookDependencies event on a static mesh records, through its partials, the two platform settings its
 * cooked data depends on: ray tracing support and card representation, each as a function dependency with its version and
 * the platform name. A save that isn't a cook and the interface's defaults record nothing.
 */
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FStaticMeshCookDependenciesTest, "Editor.Meshes.StaticMesh.CookDependencies", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FStaticMeshCookDependenciesTest::RunTest(const FString& Parameters)
{
	using namespace UE::Private::StaticMeshBuildEventsTest;

	const ITargetPlatform* TargetPlatform = GetTargetPlatformManagerRef().GetRunningTargetPlatform();
	UTEST_NOT_NULL(TEXT("The running target platform"), TargetPlatform);
	UStaticMesh* StaticMesh = CreateCubeMesh();

	FObjectSaveContextData SaveContextData;
	SaveContextData.TargetPlatform = TargetPlatform;
	UE::Cook::FCookEventContext CookContext(SaveContextData);
	StaticMesh->OnCookEvent(UE::Cook::ECookEvent::PlatformCookDependencies, CookContext);
	const TArray<UE::Cook::FCookDependency>* LoadDependencies = SaveContextData.BuildResultDependencies.Find(UE::Cook::BuildResult::NAME_Load);
	UTEST_NOT_NULL(TEXT("The cook event records load dependencies"), LoadDependencies);

	const auto FindFunction = [LoadDependencies](const TCHAR* Name) -> const UE::Cook::FCookDependency*
	{
		return LoadDependencies->FindByPredicate([Name](const UE::Cook::FCookDependency& Each) { return Each.GetFunctionName() == FName(Name); });
	};
	for (const TCHAR* Name : { TEXT("HashStaticMeshRayTracingSupportForCook"), TEXT("HashStaticMeshCardRepresentationForCook") })
	{
		const UE::Cook::FCookDependency* Dependency = FindFunction(Name);
		UTEST_NOT_NULL(*FString::Printf(TEXT("%s is recorded"), Name), Dependency);
		FCbFieldViewIterator Args = Dependency->GetFunctionArgs();
		UTEST_EQUAL(*FString::Printf(TEXT("%s records version 1"), Name), (Args++).AsInt32(), 1);
		UTEST_EQUAL(*FString::Printf(TEXT("%s records the platform"), Name), FString((Args++).AsString()), TargetPlatform->PlatformName());
	}
	const int32 NumFunctions = Algo::CountIf(*LoadDependencies, [](const UE::Cook::FCookDependency& Each) { return Each.GetType() == UE::Cook::ECookDependency::Function; });
	UTEST_EQUAL(TEXT("Only the two platform settings are recorded as functions"), NumFunctions, 2);

	FObjectSaveContextData NotCookingData;
	UE::Cook::FCookEventContext NotCookingContext(NotCookingData);
	StaticMesh->OnCookEvent(UE::Cook::ECookEvent::PlatformCookDependencies, NotCookingContext);
	UTEST_TRUE(TEXT("A save that isn't a cook records nothing"), NotCookingData.BuildResultDependencies.IsEmpty());

	FObjectSaveContextData DefaultsData;
	DefaultsData.TargetPlatform = TargetPlatform;
	UE::Cook::FCookEventContext DefaultsContext(DefaultsData);
	IStaticMeshBuildEditorEvents::Get(static_cast<UStaticMesh*>(nullptr)).RecordPlatformCookDependencies(DefaultsContext);
	UTEST_TRUE(TEXT("The defaults record nothing"), DefaultsData.BuildResultDependencies.IsEmpty());
	return true;
}

/**
 * UStaticMesh::BatchBuild hands the whole input to the class default object's build partial, which builds each eligible mesh
 * once, through that mesh's own partial: nulls, the class default object and repeated meshes don't build again, with the
 * threaded batch and without it.
 */
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FStaticMeshBatchBuildOwnersTest, "Editor.Meshes.StaticMesh.BatchBuildOwners", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FStaticMeshBatchBuildOwnersTest::RunTest(const FString& Parameters)
{
	using namespace UE::Private::StaticMeshBuildEventsTest;

	TArray<FText> Errors;
	TArray<UStaticMesh*> Reported;
	auto Record = [&Reported](UStaticMesh* Mesh) { Reported.Add(Mesh); return true; };
	UStaticMesh::BatchBuild({}, /*bInSilent*/ true, Record, &Errors);
	UStaticMesh::BatchBuild({ nullptr, nullptr }, /*bInSilent*/ true, Record, &Errors);
	UTEST_EQUAL(TEXT("Empty and null batches report no mesh"), Reported.Num(), 0);
	UTEST_EQUAL(TEXT("Empty and null batches add no errors"), Errors.Num(), 0);

	for (const int32 DisableThreadedBuild : { 1, 0 })
	{
		const FScopedCVar<int32> BuildMode(TEXT("r.StaticMesh.DisableThreadedBuild"), DisableThreadedBuild);
		UStaticMesh* A = CreateCubeMesh();
		UStaticMesh* B = CreateCubeMesh();
		FBuildNotificationCounter CounterA;
		FBuildNotificationCounter CounterB;
		CounterA.Watch(A);
		CounterB.Watch(B);

		// Requesting errors keeps the builds off the compiling manager.
		Reported.Reset();
		UStaticMesh::BatchBuild({ nullptr, GetMutableDefault<UStaticMesh>(), A, nullptr, B, A }, /*bInSilent*/ true, Record, &Errors);
		const FString Mode = DisableThreadedBuild ? TEXT("Serial") : TEXT("Threaded");
		UTEST_EQUAL(*(Mode + TEXT(": one report per eligible mesh")), Reported.Num(), 2);
		UTEST_TRUE(*(Mode + TEXT(": both meshes are reported")), Reported.Contains(A) && Reported.Contains(B));
		UTEST_TRUE(*(Mode + TEXT(": both meshes are built")), HasBuiltRenderData(A) && HasBuiltRenderData(B));
		UTEST_EQUAL(*(Mode + TEXT(": the repeated mesh begins once")), CounterA.NumPreBuild, 1);
		UTEST_EQUAL(*(Mode + TEXT(": the repeated mesh finishes once")), CounterA.NumPostBuild, 1);
		UTEST_EQUAL(*(Mode + TEXT(": the other mesh begins once")), CounterB.NumPreBuild, 1);
		UTEST_EQUAL(*(Mode + TEXT(": the other mesh finishes once")), CounterB.NumPostBuild, 1);
		UTEST_FALSE(*(Mode + TEXT(": no mesh is left compiling")), A->IsCompiling() || B->IsCompiling());
		UTEST_FALSE(TEXT("The class default object is not built"), HasBuiltRenderData(GetMutableDefault<UStaticMesh>()));
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FStaticMeshBuildUVShiftTest, "Editor.Meshes.StaticMesh.BuildUVShift", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FStaticMeshBuildUVShiftTest::RunTest(const FString& Parameters)
{
	UStaticMesh* Mesh = UE::Private::StaticMeshBuildEventsTest::CreateCubeMesh();
	FStaticMeshEditorData& EditorData = Mesh->GetPartial<FStaticMeshEditorData>();
	EditorData.GetSourceModel(0).BuildSettings.bGenerateLightmapUVs = false;
	FStaticMeshEngineData& Data = Mesh->GetPartial<FStaticMeshEngineData>();
	Data.SetLightMapCoordinateIndex(0);
	UTEST_TRUE(TEXT("Add a spare channel"), EditorData.AddUVChannel(0));
	UTEST_TRUE(TEXT("Insert above the index"), EditorData.InsertUVChannel(0, 1));
	UTEST_EQUAL(TEXT("Insertion above the index leaves it alone"), Data.GetLightMapCoordinateIndex(), 0);
	UTEST_TRUE(TEXT("Insert at the index"), EditorData.InsertUVChannel(0, 0));
	UTEST_EQUAL(TEXT("Insertion at the index moves it up"), Data.GetLightMapCoordinateIndex(), 1);
	UTEST_TRUE(TEXT("Remove at the index"), EditorData.RemoveUVChannel(0, 1));
	UTEST_EQUAL(TEXT("Removal at the index leaves it alone"), Data.GetLightMapCoordinateIndex(), 1);
	UTEST_TRUE(TEXT("Remove below the index"), EditorData.RemoveUVChannel(0, 0));
	UTEST_EQUAL(TEXT("Removal below the index moves it down"), Data.GetLightMapCoordinateIndex(), 0);
	return true;
}

/**
 * The rebuild that a Nanite assembly runs when one of its part meshes was built, through its partial: the mesh is not
 * rebuilt while its render data has its current key, and is rebuilt, once, when a setting that is part of its key changed.
 */
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FStaticMeshAssemblyReferenceBuiltTest, "Editor.Meshes.StaticMesh.AssemblyReferenceBuilt", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FStaticMeshAssemblyReferenceBuiltTest::RunTest(const FString& Parameters)
{
	using namespace UE::Private::StaticMeshBuildEventsTest;

	const FString EditedKey = GetFreshBuildKey([](UStaticMesh& Mesh) { Mesh.GetNaniteSettings().bEnabled = true; });
	UTEST_FALSE(TEXT("The edited mesh builds"), EditedKey.IsEmpty());

	UStaticMesh* StaticMesh = CreateCubeMesh();
	TArray<FText> Errors;
	StaticMesh->Build(/*bInSilent*/ true, &Errors);
	UTEST_TRUE(TEXT("Render data was built"), HasBuiltRenderData(StaticMesh));
	UTEST_NOT_EQUAL(TEXT("The Nanite setting is part of the key"), GetRenderDataKey(StaticMesh), EditedKey);

	FBuildNotificationCounter Counter;
	Counter.Watch(StaticMesh);

	IStaticMeshBuildEditorEvents::Get(StaticMesh).OnNaniteAssemblyReferenceBuilt();
	FStaticMeshCompilingManager::Get().FinishCompilation({ StaticMesh });
	UTEST_EQUAL(TEXT("Current key: no rebuild"), Counter.NumPreBuild, 0);

	StaticMesh->GetNaniteSettings().bEnabled = true;
	IStaticMeshBuildEditorEvents::Get(StaticMesh).OnNaniteAssemblyReferenceBuilt();
	FStaticMeshCompilingManager::Get().FinishCompilation({ StaticMesh });
	UTEST_EQUAL(TEXT("Stale key: one rebuild"), Counter.NumPreBuild, 1);
	UTEST_EQUAL(TEXT("Stale key: one post-build notification"), Counter.NumPostBuild, 1);
	UTEST_EQUAL(TEXT("Stale key: the render data has the new key"), GetRenderDataKey(StaticMesh), EditedKey);

	return true;
}

/**
 * The lighting guid that the build sets from the inputs of the static lighting: two builds of the same mesh get the same
 * guid, and a different light map resolution gives a different one.
 */
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FStaticMeshDeterministicLightingGuidTest, "Editor.Meshes.StaticMesh.DeterministicLightingGuid", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FStaticMeshDeterministicLightingGuidTest::RunTest(const FString& Parameters)
{
	using namespace UE::Private::StaticMeshBuildEventsTest;

	auto BuildGuid = [](int32 LightMapResolution)
	{
		UStaticMesh* StaticMesh = CreateCubeMesh();
		StaticMesh->GetPartial<FStaticMeshEngineData>().SetLightMapResolution(LightMapResolution);
		TArray<FText> Errors;
		StaticMesh->Build(/*bInSilent*/ true, &Errors);
		return StaticMesh->GetLightingGuid();
	};

	const FGuid First = BuildGuid(64);
	const FGuid Second = BuildGuid(64);
	const FGuid Other = BuildGuid(128);
	UTEST_TRUE(TEXT("The build sets a guid"), First.IsValid());
	UTEST_EQUAL(TEXT("Same inputs: same guid"), First, Second);
	UTEST_NOT_EQUAL(TEXT("Other light map resolution: other guid"), First, Other);

	UStaticMesh* Unbuilt = NewObject<UStaticMesh>(GetTransientPackage(), NAME_None, RF_Transient);
	const FGuid UnbuiltGuid = Unbuilt->GetLightingGuid();
	UTEST_FALSE(TEXT("Without render data the guid is not computed"), Unbuilt->GetPartial<FStaticMeshBuildEvents>().ComputeDeterministicLightingGuid());
	UTEST_EQUAL(TEXT("Without render data the guid is kept"), Unbuilt->GetLightingGuid(), UnbuiltGuid);

	return true;
}

/**
 * The socket functions of FStaticMeshSocketFunctions on a component in a scene: the matrix and the transform are the socket's
 * relative transform followed by the component's, and AttachActor moves the actor to the socket and attaches it there,
 * but not to a component the actor owns.
 */
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FStaticMeshSocketFunctionsTest, "Editor.Meshes.StaticMesh.SocketFunctions", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FStaticMeshSocketFunctionsTest::RunTest(const FString& Parameters)
{
	using namespace UE::Private::StaticMeshBuildEventsTest;

	UStaticMesh* StaticMesh = CreateCubeMesh();
	UStaticMeshSocket* Socket = NewObject<UStaticMeshSocket>(StaticMesh);
	Socket->SocketName = TEXT("TestSocket");
	Socket->RelativeLocation = FVector(10.0, 20.0, 30.0);
	Socket->RelativeRotation = FRotator(0.0, 90.0, 0.0);
	Socket->RelativeScale = FVector(2.0);
	StaticMesh->AddSocket(Socket);
	UTEST_EQUAL(TEXT("The socket script path is unchanged"), UStaticMeshSocket::StaticClass()->GetPathName(), FString(TEXT("/Script/Engine.StaticMeshSocket")));

	FMeshInPreviewScene Scene(StaticMesh);
	const FTransform ComponentTransform(FRotator(0.0, 0.0, 45.0), FVector(100.0, 0.0, 0.0), FVector(3.0));
	Scene.Component->SetWorldTransform(ComponentTransform);

	const FTransform ExpectedTransform = FTransform(Socket->RelativeRotation, Socket->RelativeLocation, Socket->RelativeScale) * ComponentTransform;
	const FTransform SocketTransform = FStaticMeshSocketFunctions::GetSocketTransform(*Socket, *Scene.Component);
	UTEST_TRUE(TEXT("GetSocketTransform: socket then component"), SocketTransform.Equals(ExpectedTransform, UE_KINDA_SMALL_NUMBER));
	UTEST_TRUE(TEXT("GetSocketTransform: the component's socket query agrees"), Scene.Component->GetSocketTransform(Socket->SocketName).Equals(SocketTransform, UE_KINDA_SMALL_NUMBER));
	UTEST_TRUE(TEXT("GetSocketTransform: in component space it is the socket's relative transform"),
		Scene.Component->GetSocketTransform(Socket->SocketName, RTS_Component).Equals(FTransform(Socket->RelativeRotation, Socket->RelativeLocation, Socket->RelativeScale), UE_KINDA_SMALL_NUMBER));

	const FMatrix ExpectedMatrix = FScaleRotationTranslationMatrix(Socket->RelativeScale, Socket->RelativeRotation, Socket->RelativeLocation) * ComponentTransform.ToMatrixWithScale();
	UTEST_TRUE(TEXT("GetSocketMatrix: socket then component"), FStaticMeshSocketFunctions::GetSocketMatrix(*Socket, *Scene.Component).Equals(ExpectedMatrix, UE_KINDA_SMALL_NUMBER));

	AActor* Actor = Scene.PreviewScene.GetWorld()->SpawnActor<AStaticMeshActor>();
	UTEST_NOT_NULL(TEXT("Spawned an actor"), Actor);
	// A static root can't attach to the movable component.
	Actor->GetRootComponent()->SetMobility(EComponentMobility::Movable);
	UTEST_TRUE(TEXT("AttachActor: attached"), FStaticMeshSocketFunctions::AttachActor(*Socket, *Actor, *Scene.Component));
	UTEST_TRUE(TEXT("AttachActor: the root is attached to the component"), Actor->GetRootComponent()->GetAttachParent() == Scene.Component);
	UTEST_EQUAL(TEXT("AttachActor: at the socket"), Actor->GetRootComponent()->GetAttachSocketName(), Socket->SocketName);
	UTEST_TRUE(TEXT("AttachActor: moved to the socket"), Actor->GetActorLocation().Equals(ExpectedMatrix.GetOrigin(), UE_KINDA_SMALL_NUMBER));

	AStaticMeshActor* OwningActor = Scene.PreviewScene.GetWorld()->SpawnActor<AStaticMeshActor>();
	UTEST_NOT_NULL(TEXT("Spawned an owning actor"), OwningActor);
	UTEST_FALSE(TEXT("AttachActor: not to a component of the actor itself"), FStaticMeshSocketFunctions::AttachActor(*Socket, *OwningActor, *OwningActor->GetStaticMeshComponent()));

	return true;
}

/**
 * A static mesh picks its MinLOD per quality level when the engine's UseStaticMeshMinLODPerQualityLevels is set, and per
 * platform otherwise. The mesh must follow the live engine setting: a change to the property, as a config reload or a
 * hotfix makes, takes effect at once.
 */
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FStaticMeshMinLODPerQualityLevelSettingTest, "Editor.Meshes.StaticMesh.MinLODPerQualityLevelSetting", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FStaticMeshMinLODPerQualityLevelSettingTest::RunTest(const FString& Parameters)
{
	UTEST_NOT_NULL(TEXT("The engine exists"), GEngine);

	// Mesh post-load reads the setting, possibly off the game thread: let pending loads and compiles finish before changing it.
	FlushAsyncLoading();
	FAssetCompilingManager::Get().FinishAllCompilation();

	const bool bSavedSetting = GEngine->UseStaticMeshMinLODPerQualityLevels;
	ON_SCOPE_EXIT { GEngine->UseStaticMeshMinLODPerQualityLevels = bSavedSetting; };

	UStaticMesh* StaticMesh = NewObject<UStaticMesh>(GetTransientPackage(), NAME_None, RF_Transient);
	StaticMesh->SetMinLOD(FPerPlatformInt(1));
	StaticMesh->SetQualityLevelMinLOD(FPerQualityLevelInt(2));

	GEngine->UseStaticMeshMinLODPerQualityLevels = true;
	UTEST_EQUAL(TEXT("Setting on: the quality level MinLOD"), StaticMesh->GetMinLODIdx(/*bForceLowestLODIdx=*/ true), 2);

	GEngine->UseStaticMeshMinLODPerQualityLevels = false;
	UTEST_EQUAL(TEXT("Setting off: the platform MinLOD"), StaticMesh->GetMinLODIdx(/*bForceLowestLODIdx=*/ true), 1);

	GEngine->UseStaticMeshMinLODPerQualityLevels = true;
	UTEST_EQUAL(TEXT("Setting on again: the quality level MinLOD"), StaticMesh->GetMinLODIdx(/*bForceLowestLODIdx=*/ true), 2);

	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
