// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Components/SplineMeshComponent.h"
#include "CoreMinimal.h"
#include "Editor.h"
#include "Engine/StaticMesh.h"
#include "Engine/World.h"
#include "LocalVertexFactory.h"
#include "MaterialDomain.h"
#include "Materials/Material.h"
#include "MeshDescription.h"
#include "Misc/AutomationTest.h"
#include "RenderingThread.h"
#include "StaticMeshDescription.h"
#include "StaticMeshEditorData.h"
#include "StaticMeshEngineData.h"
#include "StaticMeshResources.h"
#include "UObject/Package.h"

#if WITH_DEV_AUTOMATION_TESTS

namespace UE::Private::StaticMeshVertexFactoriesTest
{

// Builds a cube mesh synchronously, so its render data and vertex factories are initialized on return.
UStaticMesh* BuildCubeMesh(const FMeshNaniteSettings& NaniteSettings, bool bRayTracingProxy = false)
{
	const FName MaterialSlotName(TEXT("TestMaterialSlot"));

	UStaticMesh* StaticMesh = NewObject<UStaticMesh>(GetTransientPackage(), NAME_None, RF_Transient);
	StaticMesh->GetStaticMaterials().Add(FStaticMaterial(UMaterial::GetDefaultMaterial(MD_Surface), MaterialSlotName, MaterialSlotName));
	StaticMesh->SetNaniteSettings(NaniteSettings);
	StaticMesh->GetRayTracingProxySettings().bEnabled = bRayTracingProxy;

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

	// Requesting errors keeps the build synchronous.
	TArray<FText> Errors;
	StaticMesh->Build(/*bInSilent*/ true, &Errors);
	FlushRenderingCommands();
	return StaticMesh;
}

// The ray tracing proxy's own LOD vertex factories, or null when the proxy uses the rendering LODs. The mesh builder
// makes its own LODs only for a Nanite mesh with ray tracing proxies enabled, on a target platform that uses ray tracing.
const FStaticMeshVertexFactories* GetRayTracingProxyOwnVertexFactories(const FStaticMeshRenderData* RenderData)
{
	const FStaticMeshRayTracingProxy* RayTracingProxy = RenderData ? RenderData->RayTracingProxy : nullptr;
	if (RayTracingProxy && !RayTracingProxy->bUsingRenderingLODs && RayTracingProxy->LODVertexFactories && RayTracingProxy->LODVertexFactories->Num() > 0)
	{
		return &(*RayTracingProxy->LODVertexFactories)[0];
	}
	return nullptr;
}

// Re-inits the mesh's render resources, so its vertex factories pick up the mesh's current values.
void ReinitRenderResources(UStaticMesh* StaticMesh)
{
	StaticMesh->ReleaseResources();
	FlushRenderingCommands();
	StaticMesh->InitResources();
	FlushRenderingCommands();
}

} // namespace UE::Private::StaticMeshVertexFactoriesTest

/**
 * The render data's vertex factories take their light map UV channel and coarse proxy flag from the owning mesh, which
 * passes them in when the render data inits its LODs: the light map channel is the mesh's (clamped to the last UV channel
 * the vertex buffer has) for both the plain and the vertex color factory, and the coarse proxy flag is set exactly for
 * Nanite meshes that keep less than all fallback triangles. The ray tracing proxy's own LODs get the same values.
 */
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FStaticMeshVertexFactoriesInitParamsTest, "Editor.Meshes.StaticMesh.VertexFactories.InitParams", EAutomationTestFlags::EditorContext | EAutomationTestFlags::NonNullRHI | EAutomationTestFlags::EngineFilter)

bool FStaticMeshVertexFactoriesInitParamsTest::RunTest(const FString& Parameters)
{
	using namespace UE::Private::StaticMeshVertexFactoriesTest;

	// Light map UV channel: passed through within range, clamped past it. A reduced fallback percentage alone, with
	// Nanite off, does not make a coarse proxy.
	{
		FMeshNaniteSettings NaniteOffReducedFallback;
		NaniteOffReducedFallback.bEnabled = false;
		NaniteOffReducedFallback.FallbackTarget = ENaniteFallbackTarget::PercentTriangles;
		NaniteOffReducedFallback.FallbackPercentTriangles = 0.5f;
		UStaticMesh* StaticMesh = BuildCubeMesh(NaniteOffReducedFallback);
		const FStaticMeshRenderData* RenderData = StaticMesh->GetRenderData();
		UTEST_NOT_NULL(TEXT("The mesh has render data"), RenderData);
		UTEST_TRUE(TEXT("The render data has a LOD"), RenderData->LODResources.Num() > 0 && UE::StaticMesh::GetLODVertexFactories(*RenderData).Num() > 0);

		const int32 NumTexCoords = (int32)RenderData->LODResources[0].VertexBuffers.StaticMeshVertexBuffer.GetNumTexCoords();
		// The build generates light map UVs in a second channel, so channel 0 is in range and is not what the clamp gives.
		UTEST_TRUE(TEXT("The built cube has at least two UV channels"), NumTexCoords >= 2);

		const int32 InRangeIndex = 0;
		StaticMesh->GetPartial<FStaticMeshEngineData>().SetLightMapCoordinateIndex(InRangeIndex);
		ReinitRenderResources(StaticMesh);
		UTEST_EQUAL(TEXT("In range: the vertex factory reads the mesh's light map channel"), UE::StaticMesh::GetLODVertexFactories(*RenderData)[0].VertexFactory.GetLightMapCoordinateIndex(), InRangeIndex);
		UTEST_EQUAL(TEXT("In range: the vertex color factory reads the mesh's light map channel"), UE::StaticMesh::GetLODVertexFactories(*RenderData)[0].VertexFactoryOverrideColorVertexBuffer.GetLightMapCoordinateIndex(), InRangeIndex);

		StaticMesh->GetPartial<FStaticMeshEngineData>().SetLightMapCoordinateIndex(NumTexCoords + 4);
		ReinitRenderResources(StaticMesh);
		UTEST_EQUAL(TEXT("Past the last channel: the vertex factory clamps to the last channel"), UE::StaticMesh::GetLODVertexFactories(*RenderData)[0].VertexFactory.GetLightMapCoordinateIndex(), NumTexCoords - 1);
		UTEST_EQUAL(TEXT("Past the last channel: the vertex color factory clamps to the last channel"), UE::StaticMesh::GetLODVertexFactories(*RenderData)[0].VertexFactoryOverrideColorVertexBuffer.GetLightMapCoordinateIndex(), NumTexCoords - 1);

		UTEST_FALSE(TEXT("Without Nanite a reduced fallback percentage does not make a coarse proxy"), UE::StaticMesh::GetLODVertexFactories(*RenderData)[0].VertexFactory.IsCoarseProxyMesh());
	}

	// The ray tracing proxy's own LODs get the same values from the mesh, when the build made them.
	bool bCoveredRayTracingProxyOwnLODs = false;

	// Coarse proxy: set only when Nanite keeps less than all fallback triangles.
	{
		FMeshNaniteSettings ReducedFallback;
		ReducedFallback.bEnabled = true;
		ReducedFallback.FallbackTarget = ENaniteFallbackTarget::PercentTriangles;
		ReducedFallback.FallbackPercentTriangles = 0.5f;
		UStaticMesh* StaticMesh = BuildCubeMesh(ReducedFallback, /*bRayTracingProxy*/ true);
		const FStaticMeshRenderData* RenderData = StaticMesh->GetRenderData();
		UTEST_NOT_NULL(TEXT("The Nanite mesh has render data"), RenderData);
		UTEST_TRUE(TEXT("The Nanite mesh has a fallback LOD"), UE::StaticMesh::GetLODVertexFactories(*RenderData).Num() > 0);
		UTEST_TRUE(TEXT("Nanite with a reduced fallback: the vertex factory is a coarse proxy"), UE::StaticMesh::GetLODVertexFactories(*RenderData)[0].VertexFactory.IsCoarseProxyMesh());
		UTEST_TRUE(TEXT("Nanite with a reduced fallback: the vertex color factory is a coarse proxy"), UE::StaticMesh::GetLODVertexFactories(*RenderData)[0].VertexFactoryOverrideColorVertexBuffer.IsCoarseProxyMesh());

		if (const FStaticMeshVertexFactories* RayTracingVertexFactories = GetRayTracingProxyOwnVertexFactories(RenderData))
		{
			bCoveredRayTracingProxyOwnLODs = true;
			const int32 NumTexCoords = (int32)RenderData->RayTracingProxy->LODs[0].VertexBuffers->StaticMeshVertexBuffer.GetNumTexCoords();
			StaticMesh->GetPartial<FStaticMeshEngineData>().SetLightMapCoordinateIndex(NumTexCoords + 4);
			ReinitRenderResources(StaticMesh);
			RayTracingVertexFactories = GetRayTracingProxyOwnVertexFactories(StaticMesh->GetRenderData());
			UTEST_NOT_NULL(TEXT("The ray tracing proxy keeps its own LODs across a re-init"), RayTracingVertexFactories);
			UTEST_EQUAL(TEXT("The ray tracing proxy's own vertex factory clamps the mesh's light map channel"), RayTracingVertexFactories->VertexFactory.GetLightMapCoordinateIndex(), NumTexCoords - 1);
			UTEST_TRUE(TEXT("The ray tracing proxy's own vertex factory gets the coarse proxy flag"), RayTracingVertexFactories->VertexFactory.IsCoarseProxyMesh());
		}
	}
	{
		FMeshNaniteSettings FullFallback;
		FullFallback.bEnabled = true;
		FullFallback.FallbackTarget = ENaniteFallbackTarget::PercentTriangles;
		FullFallback.FallbackPercentTriangles = 1.0f;
		UStaticMesh* StaticMesh = BuildCubeMesh(FullFallback);
		const FStaticMeshRenderData* RenderData = StaticMesh->GetRenderData();
		UTEST_NOT_NULL(TEXT("The Nanite mesh has render data"), RenderData);
		UTEST_TRUE(TEXT("The Nanite mesh has a fallback LOD"), UE::StaticMesh::GetLODVertexFactories(*RenderData).Num() > 0);
		UTEST_FALSE(TEXT("Nanite with the full fallback: the vertex factory is not a coarse proxy"), UE::StaticMesh::GetLODVertexFactories(*RenderData)[0].VertexFactory.IsCoarseProxyMesh());
	}

	if (!bCoveredRayTracingProxyOwnLODs)
	{
		AddWarning(TEXT("Not covered: the ray tracing proxy's own LOD vertex factories. The build makes them only on a target platform that uses ray tracing, and this editor's platform does not."));
	}

	return true;
}

/**
 * A spline mesh creates its vertex factories in the static mesh's spline slots on first use. The slots are typed as the
 * local vertex factory base, hold the spline mesh vertex factory, and the render data's release deletes them and clears
 * the slots and the initialized mask, so a later init creates them again.
 */
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FStaticMeshVertexFactoriesSplineSlotsTest, "Editor.Meshes.StaticMesh.VertexFactories.SplineSlots", EAutomationTestFlags::EditorContext | EAutomationTestFlags::NonNullRHI | EAutomationTestFlags::EngineFilter)

bool FStaticMeshVertexFactoriesSplineSlotsTest::RunTest(const FString& Parameters)
{
	using namespace UE::Private::StaticMeshVertexFactoriesTest;

	UWorld* World = GEditor ? GEditor->GetEditorWorldContext().World() : nullptr;
	UTEST_NOT_NULL(TEXT("An editor world exists"), World);

	UStaticMesh* StaticMesh = BuildCubeMesh(FMeshNaniteSettings());
	FStaticMeshRenderData* RenderData = StaticMesh->GetRenderData();
	UTEST_NOT_NULL(TEXT("The mesh has render data"), RenderData);
	UTEST_TRUE(TEXT("The render data has a LOD"), UE::StaticMesh::GetLODVertexFactories(*RenderData).Num() > 0);

	// Outered to the world and never registered: the spline mesh only needs the world for its feature level.
	USplineMeshComponent* SplineMesh = NewObject<USplineMeshComponent>(World, NAME_None, RF_Transient);
	SplineMesh->SetStaticMesh(StaticMesh);

	FStaticMeshVertexFactories& VertexFactories = UE::StaticMesh::GetLODVertexFactories(*RenderData)[0];
	UTEST_NULL(TEXT("Before first use the spline slot is empty"), VertexFactories.SplineVertexFactory);

	SplineMesh->InitVertexFactory(0, nullptr);
	FlushRenderingCommands();
	UTEST_NOT_NULL(TEXT("First use fills the spline slot"), VertexFactories.SplineVertexFactory);
	UTEST_EQUAL(TEXT("The spline slot holds a spline mesh vertex factory"), VertexFactories.SplineVertexFactory->GetType()->GetFName(), FName(TEXT("FSplineMeshVertexFactory")));
	UTEST_TRUE(TEXT("The spline slot's vertex factory is initialized"), VertexFactories.SplineVertexFactory->IsInitialized());
	UTEST_NULL(TEXT("The vertex color spline slot stays empty until a spline mesh asks for it"), VertexFactories.SplineVertexFactoryOverrideColorVertexBuffer);
	UTEST_EQUAL(TEXT("The initialized mask records the plain slot"), (int32)VertexFactories.SplineVertexFactoryInitializedMask.load(), 1);

	StaticMesh->ReleaseResources();
	FlushRenderingCommands();
	UTEST_NULL(TEXT("Release deletes the spline vertex factory and clears its slot"), VertexFactories.SplineVertexFactory);
	UTEST_EQUAL(TEXT("Release clears the initialized mask"), (int32)VertexFactories.SplineVertexFactoryInitializedMask.load(), 0);

	StaticMesh->InitResources();
	SplineMesh->InitVertexFactory(0, nullptr);
	FlushRenderingCommands();
	UTEST_NOT_NULL(TEXT("After a re-init, first use creates the spline vertex factory again"), UE::StaticMesh::GetLODVertexFactories(*RenderData)[0].SplineVertexFactory);

	StaticMesh->ReleaseResources();
	FlushRenderingCommands();
	return true;
}

/**
 * The render data only points to its vertex factories. InitResources makes them, one per LOD, the first time; release keeps them, so
 * render thread readers of a released render data never see them change, and a re-init reuses them; freeing the LOD resources (which
 * destruction, loading and a rebuild do) frees them, and the next init makes them for the new LODs. Allocating LOD resources makes none.
 * A ray tracing proxy that uses the rendering LODs has no vertex factories of its own and renders with the render data's.
 */
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FStaticMeshVertexFactoriesLifetimeTest, "Editor.Meshes.StaticMesh.VertexFactories.Lifetime", EAutomationTestFlags::EditorContext | EAutomationTestFlags::NonNullRHI | EAutomationTestFlags::EngineFilter)

bool FStaticMeshVertexFactoriesLifetimeTest::RunTest(const FString& Parameters)
{
	using namespace UE::Private::StaticMeshVertexFactoriesTest;

	{
		FStaticMeshRenderData NeverInitialized;
		NeverInitialized.AllocateLODResources(2);
		UTEST_NULL(TEXT("Allocating LOD resources makes no vertex factories"), NeverInitialized.LODVertexFactories);
		UTEST_EQUAL(TEXT("A render data that was never initialized has no vertex factories to read"), UE::StaticMesh::GetLODVertexFactories(NeverInitialized).Num(), 0);
		UTEST_EQUAL(TEXT("Nor ray tracing ones"), UE::StaticMesh::GetRayTracingLODVertexFactories(NeverInitialized).Num(), 0);
	}

	UStaticMesh* StaticMesh = BuildCubeMesh(FMeshNaniteSettings());
	FStaticMeshRenderData* RenderData = StaticMesh->GetRenderData();
	UTEST_NOT_NULL(TEXT("The mesh has render data"), RenderData);
	UTEST_TRUE(TEXT("The built mesh is initialized"), RenderData->IsInitialized());
	UTEST_NOT_NULL(TEXT("InitResources made the vertex factories"), RenderData->LODVertexFactories);
	UTEST_TRUE(TEXT("The built mesh has LODs"), RenderData->LODResources.Num() > 0);
	UTEST_EQUAL(TEXT("One vertex factory set per LOD"), UE::StaticMesh::GetLODVertexFactories(*RenderData).Num(), RenderData->LODResources.Num());
	UTEST_TRUE(TEXT("The LOD's vertex factory is initialized"), UE::StaticMesh::GetLODVertexFactories(*RenderData)[0].VertexFactory.IsInitialized());

	const TArray<FStaticMeshVertexFactories>* const InitialVertexFactories = RenderData->LODVertexFactories;
	StaticMesh->ReleaseResources();
	FlushRenderingCommands();
	UTEST_EQUAL(TEXT("Release keeps the vertex factories"), (const void*)RenderData->LODVertexFactories, (const void*)InitialVertexFactories);
	UTEST_FALSE(TEXT("Release releases the LOD's vertex factory"), UE::StaticMesh::GetLODVertexFactories(*RenderData)[0].VertexFactory.IsInitialized());

	StaticMesh->InitResources();
	FlushRenderingCommands();
	UTEST_EQUAL(TEXT("A re-init reuses the vertex factories"), (const void*)RenderData->LODVertexFactories, (const void*)InitialVertexFactories);
	UTEST_TRUE(TEXT("A re-init initializes the LOD's vertex factory again"), UE::StaticMesh::GetLODVertexFactories(*RenderData)[0].VertexFactory.IsInitialized());

	if (const FStaticMeshRayTracingProxy* RayTracingProxy = RenderData->RayTracingProxy; RayTracingProxy && RayTracingProxy->bUsingRenderingLODs)
	{
		UTEST_NULL(TEXT("A ray tracing proxy on the rendering LODs has no vertex factories of its own"), RayTracingProxy->LODVertexFactories);
		UTEST_EQUAL(TEXT("It renders with the render data's"), (const void*)UE::StaticMesh::GetRayTracingLODVertexFactories(*RenderData).GetData(), (const void*)UE::StaticMesh::GetLODVertexFactories(*RenderData).GetData());
	}
	else
	{
		UTEST_EQUAL(TEXT("The ray tracing vertex factories match the proxy's own LODs, or there are none without a proxy"), UE::StaticMesh::GetRayTracingLODVertexFactories(*RenderData).Num(), RayTracingProxy ? RayTracingProxy->LODs.Num() : 0);
		AddInfo(TEXT("Skipped: a ray tracing proxy on the rendering LODs. The build makes one only when ray tracing is enabled."));
	}

	// After a rebuild the init makes one vertex factory set per new LOD (a same-count rebuild can't tell a freed set from a reused one)
	TArray<FText> Errors;
	StaticMesh->Build(/*bInSilent*/ true, &Errors);
	FlushRenderingCommands();
	RenderData = StaticMesh->GetRenderData();
	UTEST_NOT_NULL(TEXT("The rebuilt mesh has render data"), RenderData);
	UTEST_TRUE(TEXT("The rebuilt mesh is initialized"), RenderData->IsInitialized());
	UTEST_TRUE(TEXT("The rebuilt mesh has LODs"), RenderData->LODResources.Num() > 0);
	UTEST_EQUAL(TEXT("The rebuilt render data has one vertex factory set per LOD"), UE::StaticMesh::GetLODVertexFactories(*RenderData).Num(), RenderData->LODResources.Num());
	UTEST_TRUE(TEXT("The rebuilt LOD's vertex factory is initialized"), UE::StaticMesh::GetLODVertexFactories(*RenderData)[0].VertexFactory.IsInitialized());

	StaticMesh->ReleaseResources();
	FlushRenderingCommands();
	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
