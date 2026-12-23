// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "CoreMinimal.h"
#include "DerivedDataCache.h"
#include "DerivedDataCachePolicy.h"
#include "DerivedDataCacheRecord.h"
#include "DerivedDataRequestOwner.h"
#include "Engine/StaticMesh.h"
#include "Engine/StaticMeshSourceData.h"
#include "HAL/IConsoleManager.h"
#include "Interfaces/ITargetPlatformManagerModule.h"
#include "MaterialDomain.h"
#include "Materials/Material.h"
#include "MeshDescription.h"
#include "Misc/AutomationTest.h"
#include "Misc/ScopeExit.h"
#include "Rendering/NaniteResources.h"
#include "StaticMeshAttributes.h"
#include "StaticMeshBuild/StaticMeshBuildEvents.h"
#include "StaticMeshCompiler.h"
#include "StaticMeshDescription.h"
#include "StaticMeshEditorData.h"
#include "StaticMeshNaniteBuildData.h"
#include "StaticMeshNaniteData.h"
#include "StaticMeshNaniteDataCache.h"
#include "StaticMeshResources.h"
#include "UObject/Package.h"

#if WITH_DEV_AUTOMATION_TESTS

/**
 * Verifies the NaniteMesh cache record: a rebuild with identical inputs reproduces identical
 * Nanite resources and LOD0 fallback buffers from the record, the record key is decoupled from
 * non-Nanite inputs (LOD reduction settings), and meshes that do not use the Nanite build have
 * no record.
 */
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FStaticMeshNaniteCacheRecordTest, "Editor.Meshes.StaticMesh.NaniteMeshCacheRecord", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

namespace UE::Private::StaticMeshNaniteCacheRecordTest
{

UStaticMesh* CreateTestStaticMesh(bool bNaniteEnabled)
{
	const FName MaterialSlotName(TEXT("TestMaterialSlot"));

	UStaticMesh* StaticMesh = NewObject<UStaticMesh>(GetTransientPackage(), NAME_None, RF_Transient);
	StaticMesh->GetStaticMaterials().Add(FStaticMaterial(UMaterial::GetDefaultMaterial(MD_Surface), MaterialSlotName, MaterialSlotName));
	StaticMesh->GetNaniteSettings().bEnabled = bNaniteEnabled;

	StaticMesh->GetPartial<FStaticMeshEditorData>().SetNumSourceModels(1);
	UStaticMeshDescription* StaticMeshDescription = UStaticMesh::CreateStaticMeshDescription();
	const FPolygonGroupID PolygonGroupID = StaticMeshDescription->CreatePolygonGroup();
	StaticMeshDescription->SetPolygonGroupMaterialSlotName(PolygonGroupID, MaterialSlotName);
	FPolygonID PolygonIDs[6];
	StaticMeshDescription->CreateCube(FVector::ZeroVector, FVector(50.0), PolygonGroupID,
		PolygonIDs[0], PolygonIDs[1], PolygonIDs[2], PolygonIDs[3], PolygonIDs[4], PolygonIDs[5]);

	FMeshDescription* MeshDescription = StaticMesh->GetPartial<FStaticMeshEditorData>().CreateMeshDescription(0);
	*MeshDescription = StaticMeshDescription->GetMeshDescription();

	UStaticMesh::FCommitMeshDescriptionParams Params;
	Params.bUseHashAsGuid = true;
	Params.bMarkPackageDirty = false;
	StaticMesh->GetPartial<FStaticMeshEditorData>().CommitMeshDescription(0, Params);

	return StaticMesh;
}

/** A Nanite-enabled flat grid of NumQuadsPerSide^2 quads, dense enough that the build has streaming pages beyond its root pages. */
UStaticMesh* CreateTestGridStaticMesh(int32 NumQuadsPerSide)
{
	const FName MaterialSlotName(TEXT("TestMaterialSlot"));

	FMeshDescription MeshDescription;
	FStaticMeshAttributes Attributes(MeshDescription);
	Attributes.Register();
	const FPolygonGroupID PolygonGroupID = MeshDescription.CreatePolygonGroup();
	Attributes.GetPolygonGroupMaterialSlotNames()[PolygonGroupID] = MaterialSlotName;

	const int32 NumVerticesPerSide = NumQuadsPerSide + 1;
	TVertexAttributesRef<FVector3f> Positions = Attributes.GetVertexPositions();
	TArray<FVertexID> Vertices;
	Vertices.Reserve(NumVerticesPerSide * NumVerticesPerSide);
	for (int32 Y = 0; Y < NumVerticesPerSide; ++Y)
	{
		for (int32 X = 0; X < NumVerticesPerSide; ++X)
		{
			const FVertexID VertexID = MeshDescription.CreateVertex();
			Positions[VertexID] = FVector3f(float(X), float(Y), 0.0f);
			Vertices.Add(VertexID);
		}
	}

	for (int32 Y = 0; Y < NumQuadsPerSide; ++Y)
	{
		for (int32 X = 0; X < NumQuadsPerSide; ++X)
		{
			const int32 Corner = Y * NumVerticesPerSide + X;
			const FVertexID Quad[4] = { Vertices[Corner], Vertices[Corner + 1], Vertices[Corner + NumVerticesPerSide + 1], Vertices[Corner + NumVerticesPerSide] };
			const int32 QuadTriangles[2][3] = { { 0, 1, 2 }, { 0, 2, 3 } };
			for (const int32 (&Triangle)[3] : QuadTriangles)
			{
				const FVertexInstanceID TriangleInstances[3] = {
					MeshDescription.CreateVertexInstance(Quad[Triangle[0]]),
					MeshDescription.CreateVertexInstance(Quad[Triangle[1]]),
					MeshDescription.CreateVertexInstance(Quad[Triangle[2]]) };
				MeshDescription.CreateTriangle(PolygonGroupID, TriangleInstances);
			}
		}
	}

	UStaticMesh* StaticMesh = NewObject<UStaticMesh>(GetTransientPackage(), NAME_None, RF_Transient);
	StaticMesh->GetStaticMaterials().Add(FStaticMaterial(UMaterial::GetDefaultMaterial(MD_Surface), MaterialSlotName, MaterialSlotName));
	StaticMesh->GetNaniteSettings().bEnabled = true;
	StaticMesh->GetPartial<FStaticMeshEditorData>().SetNumSourceModels(1);
	*StaticMesh->GetPartial<FStaticMeshEditorData>().CreateMeshDescription(0) = MoveTemp(MeshDescription);

	UStaticMesh::FCommitMeshDescriptionParams Params;
	Params.bUseHashAsGuid = true;
	Params.bMarkPackageDirty = false;
	StaticMesh->GetPartial<FStaticMeshEditorData>().CommitMeshDescription(0, Params);

	return StaticMesh;
}

/**
 * Checks the cache identity the streaming manager uses to fetch the streaming pages: the NaniteMesh record key and a raw hash
 * when the pages are kept in the cache, both empty otherwise, as the build data of the mesh's running render data holds them.
 * Returns the raw hash.
 */
FIoHash TestStreamingCacheIdentity(FAutomationTestBase& Test, const TCHAR* What, UStaticMesh& StaticMesh, const UE::DerivedData::FCacheKey& NaniteMeshKey)
{
	const FStaticMeshRenderData& RenderData = *StaticMesh.GetRenderData();
	const FStaticMeshRenderDataBuildData* BuildData = StaticMesh.GetPartial<FStaticMeshBuildEvents>().FindBuildData(RenderData);
	if (!Test.TestNotNull(FString::Printf(TEXT("%s: the running render data has build data"), What), BuildData))
	{
		return FIoHash::Zero;
	}
	const FStaticMeshNaniteEditorData& EditorData = BuildData->NaniteBuildData->EditorData;
	const UE::DerivedData::FCacheKey& Key = *EditorData.DDCKey.AsCacheKey();
	if (RenderData.NaniteData->Resources.ResourceFlags & NANITE_RESOURCE_FLAG_STREAMING_DATA_IN_DDC)
	{
		Test.AddInfo(FString::Printf(TEXT("%s: streaming pages are in the cache"), What));
		Test.TestTrue(FString::Printf(TEXT("%s: pages in the cache use the NaniteMesh record key"), What), Key == NaniteMeshKey);
		Test.TestFalse(FString::Printf(TEXT("%s: pages in the cache have a raw hash"), What), EditorData.DDCRawHash.IsZero());
	}
	else
	{
		Test.TestTrue(FString::Printf(TEXT("%s: resident pages have no cache key"), What), Key.Hash.IsZero());
		Test.TestTrue(FString::Printf(TEXT("%s: resident pages have no raw hash"), What), EditorData.DDCRawHash.IsZero());
	}
	return EditorData.DDCRawHash;
}

void BuildAndWait(UStaticMesh* StaticMesh)
{
	UStaticMesh::FBuildParameters BuildParameters;
	BuildParameters.bInSilent = true;
	StaticMesh->Build(BuildParameters);

	if (StaticMesh->IsCompiling())
	{
		FStaticMeshCompilingManager::Get().FinishCompilation({ StaticMesh });
	}
}

} // namespace UE::Private::StaticMeshNaniteCacheRecordTest

bool FStaticMeshNaniteCacheRecordTest::RunTest(const FString& Parameters)
{
	using namespace UE::DerivedData;
	using namespace UE::Private::StaticMeshNaniteCacheRecordTest;

	const ITargetPlatform* RunningPlatform = GetTargetPlatformManagerRef().GetRunningTargetPlatform();
	UTEST_NOT_NULL(TEXT("Running target platform"), RunningPlatform);

	// Allow the salted test build to store its NaniteMesh record so the second build can hit it.
	IConsoleVariable* PutInTestsCVar = IConsoleManager::Get().FindConsoleVariable(TEXT("r.StaticMesh.NaniteMeshCacheRecord.PutInTests"));
	UTEST_NOT_NULL(TEXT("PutInTests console variable"), PutInTestsCVar);
	const bool bSavedPutInTests = PutInTestsCVar->GetBool();
	PutInTestsCVar->Set(true);
	ON_SCOPE_EXIT { PutInTestsCVar->Set(bSavedPutInTests); };

	UStaticMesh* StaticMesh = CreateTestStaticMesh(/*bNaniteEnabled=*/ true);
	StaticMesh->BuildCacheAutomationTestGuid = FGuid::NewGuid();
	// The build data must take the mesh's fallback setting on both a miss and a record hit, for the editor's fallback emulation.
	StaticMesh->GetNaniteSettings().GenerateFallback = ENaniteGenerateFallback::Enabled;
	auto TestFallbackSetting = [this, StaticMesh](const TCHAR* What)
	{
		const FStaticMeshRenderDataBuildData* BuildData = StaticMesh->GetPartial<FStaticMeshBuildEvents>().FindBuildData(*StaticMesh->GetRenderData());
		TestTrue(FString::Printf(TEXT("%s: the build data has the mesh's fallback setting"), What), BuildData && BuildData->NaniteBuildData->bForceGenerateNaniteFallbackMesh);
	};

	// First build: misses both records, runs the Nanite encode, and stores the NaniteMesh record.
	BuildAndWait(StaticMesh);
	UTEST_NOT_NULL(TEXT("RenderData after first build"), StaticMesh->GetRenderData());
	UTEST_TRUE(TEXT("First build produced Nanite data"), StaticMesh->GetRenderData()->HasValidNaniteData());

	FCacheKey NaniteMeshKey;
	UTEST_TRUE(TEXT("Nanite-enabled mesh has a NaniteMesh cache key"), UE::StaticMesh::TryMakeNaniteMeshCacheKey(RunningPlatform, StaticMesh, NaniteMeshKey));

	const Nanite::FResources* FirstResources = StaticMesh->GetRenderData()->GetNaniteResources();
	const TArray<uint8> FirstRootData = FirstResources->RootData;
	const int32 FirstNumPages = FirstResources->PageStreamingStates.Num();
	const FBoxSphereBounds3f FirstMeshBounds = FirstResources->MeshBounds;
	const int32 FirstLOD0Triangles = StaticMesh->GetRenderData()->LODResources[0].GetNumTriangles();
	const FString FirstDerivedDataKey = StaticMesh->GetPartial<FStaticMeshBuildEvents>().GetRenderDataDerivedDataKey();
	const FIoHash FirstStreamingRawHash = TestStreamingCacheIdentity(*this, TEXT("First build"), *StaticMesh, NaniteMeshKey);
	TestFallbackSetting(TEXT("First build"));

	// The record must exist in the cache under the computed key.
	{
		bool bRecordExists = false;
		FCacheGetRequest Request;
		Request.Name = StaticMesh->GetPathName();
		Request.Key = NaniteMeshKey;
		Request.Policy = FCacheRecordPolicy(ECachePolicy::Query | ECachePolicy::SkipData);
		FRequestOwner BlockingOwner(EPriority::Blocking);
		GetCache().Get(MakeArrayView(&Request, 1), BlockingOwner,
			[&bRecordExists](FCacheGetResponse&& Response) { bRecordExists = Response.Status == EStatus::Ok; });
		BlockingOwner.Wait();
		UTEST_TRUE(TEXT("NaniteMesh record exists after the first build"), bRecordExists);
	}

	// Second build: the salted render data record was not stored, so the build re-runs — but the
	// Nanite portion must be satisfied from the record and reproduce identical outputs.
	BuildAndWait(StaticMesh);
	UTEST_TRUE(TEXT("Second build has Nanite data"), StaticMesh->GetRenderData()->HasValidNaniteData());
	{
		const Nanite::FResources* SecondResources = StaticMesh->GetRenderData()->GetNaniteResources();
		UTEST_EQUAL(TEXT("Root data size is identical after a record hit"), SecondResources->RootData.Num(), FirstRootData.Num());
		UTEST_TRUE(TEXT("Root data bytes are identical after a record hit"), FMemory::Memcmp(SecondResources->RootData.GetData(), FirstRootData.GetData(), FirstRootData.Num()) == 0);
		UTEST_EQUAL(TEXT("Page count is identical after a record hit"), SecondResources->PageStreamingStates.Num(), FirstNumPages);
		UTEST_TRUE(TEXT("Mesh bounds are identical after a record hit"), SecondResources->MeshBounds.Origin.Equals(FirstMeshBounds.Origin) && SecondResources->MeshBounds.SphereRadius == FirstMeshBounds.SphereRadius);
		UTEST_EQUAL(TEXT("LOD0 fallback triangle count is identical after a record hit"), StaticMesh->GetRenderData()->LODResources[0].GetNumTriangles(), FirstLOD0Triangles);
		const FIoHash SecondStreamingRawHash = TestStreamingCacheIdentity(*this, TEXT("Record hit"), *StaticMesh, NaniteMeshKey);
		TestFallbackSetting(TEXT("Record hit"));
		UTEST_EQUAL(TEXT("A record hit has the raw hash of the stored pages"), SecondStreamingRawHash, FirstStreamingRawHash);
	}

	// Decoupling: a generated LOD with reduction settings changes the monolithic key but must
	// not re-key the NaniteMesh record — this is the invalidation split the record exists for.
	{
		FStaticMeshSourceModel& GeneratedLOD = StaticMesh->GetPartial<FStaticMeshEditorData>().AddSourceModel();
		GeneratedLOD.ReductionSettings.PercentTriangles = 0.5f;

		FCacheKey KeyAfterLODChange;
		UTEST_TRUE(TEXT("NaniteMesh key still computes after adding a generated LOD"), UE::StaticMesh::TryMakeNaniteMeshCacheKey(RunningPlatform, StaticMesh, KeyAfterLODChange));
		UTEST_TRUE(TEXT("NaniteMesh key is unchanged by LOD reduction settings"), KeyAfterLODChange == NaniteMeshKey);

		BuildAndWait(StaticMesh);
		UTEST_TRUE(TEXT("Monolithic derived data key changed with the added LOD"), StaticMesh->GetPartial<FStaticMeshBuildEvents>().GetRenderDataDerivedDataKey() != FirstDerivedDataKey);

		// The Nanite outputs were reused from the record across the monolithic key change.
		const Nanite::FResources* ThirdResources = StaticMesh->GetRenderData()->GetNaniteResources();
		UTEST_EQUAL(TEXT("Root data size is identical across monolithic key changes"), ThirdResources->RootData.Num(), FirstRootData.Num());
		UTEST_TRUE(TEXT("Root data bytes are identical across monolithic key changes"), FMemory::Memcmp(ThirdResources->RootData.GetData(), FirstRootData.GetData(), FirstRootData.Num()) == 0);
	}

	// Sensitivity: Nanite settings re-key the record.
	{
		StaticMesh->GetNaniteSettings().PositionPrecision = 4;
		FCacheKey KeyAfterNaniteChange;
		UTEST_TRUE(TEXT("NaniteMesh key computes after a Nanite settings change"), UE::StaticMesh::TryMakeNaniteMeshCacheKey(RunningPlatform, StaticMesh, KeyAfterNaniteChange));
		UTEST_FALSE(TEXT("NaniteMesh key changes with Nanite settings"), KeyAfterNaniteChange == NaniteMeshKey);
	}

	// Streaming pages in the cache: the build stores them in the record, and both the build and a record hit hand the
	// streaming manager the record key and the raw hash of the pages.
	{
		UStaticMesh* GridMesh = CreateTestGridStaticMesh(/*NumQuadsPerSide=*/ 160);
		GridMesh->BuildCacheAutomationTestGuid = FGuid::NewGuid();
		BuildAndWait(GridMesh);
		UTEST_TRUE(TEXT("Grid build produced Nanite data"), GridMesh->GetRenderData()->HasValidNaniteData());
		UTEST_TRUE(TEXT("Grid build keeps its streaming pages in the cache"),
			(GridMesh->GetRenderData()->GetNaniteResources()->ResourceFlags & NANITE_RESOURCE_FLAG_STREAMING_DATA_IN_DDC) != 0);

		FCacheKey GridKey;
		UTEST_TRUE(TEXT("Grid mesh has a NaniteMesh cache key"), UE::StaticMesh::TryMakeNaniteMeshCacheKey(RunningPlatform, GridMesh, GridKey));
		const FIoHash BuiltRawHash = TestStreamingCacheIdentity(*this, TEXT("Grid build"), *GridMesh, GridKey);

		BuildAndWait(GridMesh);
		const FIoHash HitRawHash = TestStreamingCacheIdentity(*this, TEXT("Grid record hit"), *GridMesh, GridKey);
		UTEST_EQUAL(TEXT("A grid record hit has the raw hash of the stored pages"), HitRawHash, BuiltRawHash);
	}

	// Negative: a mesh that does not use the Nanite build has no record key.
	{
		UStaticMesh* PlainMesh = CreateTestStaticMesh(/*bNaniteEnabled=*/ false);
		FCacheKey PlainKey;
		UTEST_FALSE(TEXT("Non-Nanite mesh has no NaniteMesh cache key"), UE::StaticMesh::TryMakeNaniteMeshCacheKey(RunningPlatform, PlainMesh, PlainKey));
	}

	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
