// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "CoreMinimal.h"
#include "Engine/StaticMesh.h"
#include "Materials/Material.h"
#include "MaterialDomain.h"
#include "MeshDescription.h"
#include "Misc/AutomationTest.h"
#include "StaticMeshAttributes.h"
#include "StaticMeshCompiler.h"
#include "StaticMeshDescription.h"
#include "StaticMeshEditorData.h"
#include "StaticMeshResources.h"
#include "UObject/Package.h"

#if WITH_DEV_AUTOMATION_TESTS

/**
 * Verifies that the load-time SectionInfoMap rebuild (UStaticMesh::RebuildSectionInfoMap) is a
 * pure function of source data — the persisted SectionInfoMap and OriginalSectionInfoMap — and
 * does not read back the (possibly derived-data-cache-fetched) render data. This is what keeps
 * built output out of the derived data key.
 */
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FStaticMeshSectionInfoPurityTest, "Editor.Meshes.StaticMesh.SectionInfoPurity", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

namespace UE::Private::StaticMeshSectionInfoPurityTest
{

UStaticMesh* CreateTestStaticMesh()
{
	const FName MaterialSlotName(TEXT("TestMaterialSlot"));

	UStaticMesh* StaticMesh = NewObject<UStaticMesh>(GetTransientPackage(), NAME_None, RF_Transient);
	// Two materials so a section can reference either index.
	StaticMesh->GetStaticMaterials().Add(FStaticMaterial(UMaterial::GetDefaultMaterial(MD_Surface), MaterialSlotName, MaterialSlotName));
	StaticMesh->GetStaticMaterials().Add(FStaticMaterial(UMaterial::GetDefaultMaterial(MD_Surface), FName(TEXT("TestMaterialSlot2")), FName(TEXT("TestMaterialSlot2"))));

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

} // namespace UE::Private::StaticMeshSectionInfoPurityTest

bool FStaticMeshSectionInfoPurityTest::RunTest(const FString& Parameters)
{
	using namespace UE::Private::StaticMeshSectionInfoPurityTest;

	UStaticMesh* StaticMesh = CreateTestStaticMesh();
	BuildAndWait(StaticMesh);
	UTEST_NOT_NULL(TEXT("RenderData after build"), StaticMesh->GetRenderData());
	UTEST_TRUE(TEXT("Built at least one LOD section"), StaticMesh->GetRenderData()->LODResources.Num() > 0 && StaticMesh->GetRenderData()->LODResources[0].Sections.Num() > 0);

	// The cube has a single LOD0 section. Make material index 1 the source-of-truth assignment.
	StaticMesh->GetSectionInfoMap().Set(0, 0, FMeshSectionInfo(1));
	StaticMesh->GetOriginalSectionInfoMap().Set(0, 0, FMeshSectionInfo(1));

	// Case 1 — valid persisted SectionInfoMap is reused even when the render data disagrees.
	{
		StaticMesh->GetRenderData()->LODResources[0].Sections[0].MaterialIndex = 0; // corrupt render data
		StaticMesh->RebuildSectionInfoMap();
		UTEST_EQUAL(TEXT("Valid persisted section info is reused, ignoring render data"), StaticMesh->GetSectionInfoMap().Get(0, 0).MaterialIndex, 1);
	}

	// Case 2 — when the persisted SectionInfoMap is invalid, the assignment is restored from
	// OriginalSectionInfoMap (source data), NOT from the corrupted render data.
	{
		StaticMesh->GetSectionInfoMap().Set(0, 0, FMeshSectionInfo(999)); // invalid material index
		StaticMesh->GetRenderData()->LODResources[0].Sections[0].MaterialIndex = 0; // corrupt render data to a *valid* but wrong index
		StaticMesh->RebuildSectionInfoMap();
		UTEST_EQUAL(TEXT("Stale persisted section info is restored from source data, not render data"), StaticMesh->GetSectionInfoMap().Get(0, 0).MaterialIndex, 1);
	}

	// Case 3 — the derivation is stable across repeated rebuilds (idempotent).
	{
		StaticMesh->RebuildSectionInfoMap();
		UTEST_EQUAL(TEXT("Section info derivation is idempotent"), StaticMesh->GetSectionInfoMap().Get(0, 0).MaterialIndex, 1);
	}

	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
