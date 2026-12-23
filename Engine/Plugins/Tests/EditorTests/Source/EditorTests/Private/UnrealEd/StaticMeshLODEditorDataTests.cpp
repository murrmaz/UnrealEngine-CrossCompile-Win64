// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "CoreMinimal.h"
#include "Components/StaticMeshComponent.h"
#include "Engine/StaticMesh.h"
#include "HAL/IConsoleManager.h"
#include "Interfaces/ITargetPlatform.h"
#include "Interfaces/ITargetPlatformManagerModule.h"
#include "MaterialDomain.h"
#include "Materials/Material.h"
#include "MeshDescription.h"
#include "MeshPaintHelpers.h"
#include "MeshUtilities.h"
#include "Misc/AutomationTest.h"
#include "Misc/ScopeExit.h"
#include "Modules/ModuleManager.h"
#include "Rendering/ColorVertexBuffer.h"
#include "Serialization/ArchiveSavePackageData.h"
#include "Serialization/MemoryReader.h"
#include "Serialization/MemoryWriter.h"
#include "StaticMeshAttributes.h"
#include "StaticMeshCompiler.h"
#include "StaticMeshComponentLODInfo.h"
#include "StaticMeshEditorData.h"
#include "StaticMeshEngineRenderData.h"
#include "StaticMeshLODGroup.h"
#include "StaticMeshResources.h"
#include "UObject/ArchiveCookContext.h"
#include "UObject/ObjectSaveContext.h"
#include "UObject/Package.h"

#if WITH_DEV_AUTOMATION_TESTS

/**
 * Builds, serializes and cooks a two-LOD static mesh and checks the editor-only data each LOD keeps in
 * FStaticMeshRenderData::LODEditorData: the wedge map the builders fill, the per-LOD derived data key the
 * cache sets for streamed LODs, and the bulk data the cook writes streamed LOD buffers through. Also runs
 * the editor tools that read the wedge map.
 */
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FStaticMeshLODEditorDataTest, "Editor.Meshes.StaticMesh.LODEditorData", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

namespace UE::Private::StaticMeshLODEditorDataTest
{

/**
 * A box of HalfSize whose triangles each have their own three vertex instances. The builder's wedge map has an
 * entry per triangle corner, so with no shared vertex instances it lines up with the vertex instances, which is
 * what mesh paint needs to use it.
 */
FMeshDescription CreateBoxWithUnsharedVertexInstances(float HalfSize, FName MaterialSlotName)
{
	FMeshDescription MeshDescription;
	FStaticMeshAttributes Attributes(MeshDescription);
	Attributes.Register();

	const FPolygonGroupID PolygonGroupID = MeshDescription.CreatePolygonGroup();
	Attributes.GetPolygonGroupMaterialSlotNames()[PolygonGroupID] = MaterialSlotName;

	// Corner I of the box is at -HalfSize or +HalfSize on X, Y and Z by bits 0, 1 and 2 of I.
	TVertexAttributesRef<FVector3f> Positions = Attributes.GetVertexPositions();
	FVertexID Corners[8];
	for (int32 CornerIndex = 0; CornerIndex < 8; ++CornerIndex)
	{
		Corners[CornerIndex] = MeshDescription.CreateVertex();
		Positions[Corners[CornerIndex]] = FVector3f(
			(CornerIndex & 1) ? HalfSize : -HalfSize,
			(CornerIndex & 2) ? HalfSize : -HalfSize,
			(CornerIndex & 4) ? HalfSize : -HalfSize);
	}

	TVertexInstanceAttributesRef<FVector2f> UVs = Attributes.GetVertexInstanceUVs();
	const int32 Faces[6][4] = { { 0, 2, 6, 4 }, { 1, 5, 7, 3 }, { 0, 4, 5, 1 }, { 2, 3, 7, 6 }, { 0, 1, 3, 2 }, { 4, 6, 7, 5 } };
	const FVector2f FaceUVs[4] = { { 0.0f, 0.0f }, { 1.0f, 0.0f }, { 1.0f, 1.0f }, { 0.0f, 1.0f } };
	const int32 FaceTriangles[2][3] = { { 0, 1, 2 }, { 0, 2, 3 } };
	for (const int32 (&Face)[4] : Faces)
	{
		for (const int32 (&Triangle)[3] : FaceTriangles)
		{
			FVertexInstanceID TriangleInstances[3];
			for (int32 Corner = 0; Corner < 3; ++Corner)
			{
				TriangleInstances[Corner] = MeshDescription.CreateVertexInstance(Corners[Face[Triangle[Corner]]]);
				UVs.Set(TriangleInstances[Corner], 0, FaceUVs[Triangle[Corner]]);
			}
			MeshDescription.CreateTriangle(PolygonGroupID, TriangleInstances);
		}
	}
	return MeshDescription;
}

/** A mesh with a box in each of two source LODs. The first LOD streams on platforms that stream static mesh LODs. */
UStaticMesh* CreateTestStaticMesh()
{
	const FName MaterialSlotName(TEXT("TestMaterialSlot"));

	UStaticMesh* StaticMesh = NewObject<UStaticMesh>(GetTransientPackage(), NAME_None, RF_Transient);
	StaticMesh->GetStaticMaterials().Add(FStaticMaterial(UMaterial::GetDefaultMaterial(MD_Surface), MaterialSlotName, MaterialSlotName));
	StaticMesh->GetPartial<FStaticMeshEditorData>().SetNumSourceModels(2);
	for (int32 LODIndex = 0; LODIndex < 2; ++LODIndex)
	{
		FMeshDescription* MeshDescription = StaticMesh->GetPartial<FStaticMeshEditorData>().CreateMeshDescription(LODIndex);
		*MeshDescription = CreateBoxWithUnsharedVertexInstances(50.0f / (LODIndex + 1), MaterialSlotName);
		StaticMesh->GetPartial<FStaticMeshEditorData>().CommitMeshDescription(LODIndex);
	}
	StaticMesh->GetNumStreamedLODs().Default = 1;
	return StaticMesh;
}

void BuildAndWait(UStaticMesh* StaticMesh)
{
	UStaticMesh::FBuildParameters BuildParameters;
	BuildParameters.bInSilent = true;
	StaticMesh->Build(BuildParameters);
	FStaticMeshCompilingManager::Get().FinishCompilation({ StaticMesh });
}

/**
 * Checks that RenderData has editor data for each LOD and that each LOD's wedge map maps every triangle corner
 * to one of its vertices. The test mesh has a vertex instance per triangle corner, so that is one entry per vertex instance.
 */
void TestWedgeMaps(FAutomationTestBase& Test, const TCHAR* What, const FStaticMeshRenderData& RenderData, const UStaticMesh& StaticMesh)
{
	if (!Test.TestEqual(FString::Printf(TEXT("%s: every LOD has editor data"), What), RenderData.LODEditorData.Num(), RenderData.LODResources.Num()))
	{
		return;
	}
	for (int32 LODIndex = 0; LODIndex < RenderData.LODResources.Num(); ++LODIndex)
	{
		const TArray<int32>& WedgeMap = RenderData.LODEditorData[LODIndex].WedgeMap;
		const FMeshDescription* MeshDescription = StaticMesh.GetPartial<FStaticMeshEditorData>().GetMeshDescription(LODIndex);
		if (!Test.TestNotNull(FString::Printf(TEXT("%s: LOD %d has a mesh description"), What, LODIndex), MeshDescription))
		{
			continue;
		}
		Test.TestEqual(FString::Printf(TEXT("%s: LOD %d maps every vertex instance"), What, LODIndex), WedgeMap.Num(), MeshDescription->VertexInstances().Num());
		const int32 NumVertices = (int32)RenderData.LODResources[LODIndex].GetNumVertices();
		Test.TestFalse(FString::Printf(TEXT("%s: LOD %d maps only to its vertices"), What, LODIndex),
			WedgeMap.ContainsByPredicate([NumVertices](int32 VertexIndex) { return VertexIndex < INDEX_NONE || VertexIndex >= NumVertices; }));
	}
}

/** Serializes RenderData as the derived data cache stores it, or for TargetPlatform's cook when it is set. */
void SaveRenderData(FStaticMeshRenderData& RenderData, UStaticMesh& StaticMesh, const ITargetPlatform* TargetPlatform, TArray<uint8>& OutBytes)
{
	FMemoryWriter Writer(OutBytes, /*bIsPersistent=*/ true);
	if (TargetPlatform == nullptr)
	{
		UE::StaticMesh::FRenderDataEngine::Serialize(RenderData, Writer, &StaticMesh, /*bCooked=*/ false);
		return;
	}
	UPackage* Package = StaticMesh.GetPackage();
	FObjectSaveContextData SaveContextData(Package, TargetPlatform, TEXT(""), SAVE_None);
	FObjectSavePackageSerializeContext SerializeContext(SaveContextData);
	FArchiveCookContext CookContext(Package, UE::Cook::ECookType::ByTheBook, UE::Cook::ECookingDLC::No, TargetPlatform, nullptr);
	FArchiveSavePackageData SavePackageData(SerializeContext, TargetPlatform, &CookContext);
	Writer.SetSavePackageData(&SavePackageData);
	UE::StaticMesh::FRenderDataEngine::Serialize(RenderData, Writer, &StaticMesh, /*bCooked=*/ true);
}

} // namespace UE::Private::StaticMeshLODEditorDataTest

bool FStaticMeshLODEditorDataTest::RunTest(const FString& Parameters)
{
	using namespace UE::Private::StaticMeshLODEditorDataTest;

	UStaticMesh* StaticMesh = CreateTestStaticMesh();
	StaticMesh->BuildCacheAutomationTestGuid = FGuid::NewGuid();
	BuildAndWait(StaticMesh);
	FStaticMeshRenderData* RenderData = StaticMesh->GetRenderData();
	UTEST_NOT_NULL(TEXT("The mesh has render data"), RenderData);
	UTEST_EQUAL(TEXT("The mesh has two LODs"), RenderData->LODResources.Num(), 2);
	UTEST_EQUAL(TEXT("The mesh has editor data for each LOD"), RenderData->LODEditorData.Num(), RenderData->LODResources.Num());

	// The mesh builder fills each LOD's wedge map.
	TestWedgeMaps(*this, TEXT("Built"), *RenderData, *StaticMesh);

	// The derived data cache's format carries the wedge maps, so loading it gives back the editor data.
	{
		TArray<uint8> Bytes;
		SaveRenderData(*RenderData, *StaticMesh, nullptr, Bytes);
		FStaticMeshRenderData Loaded;
		FMemoryReader Reader(Bytes, /*bIsPersistent=*/ true);
		UE::StaticMesh::FRenderDataEngine::Serialize(Loaded, Reader, StaticMesh, /*bCooked=*/ false);
		UTEST_FALSE(TEXT("The saved render data loads"), Reader.IsError());
		TestWedgeMaps(*this, TEXT("Loaded"), Loaded, *StaticMesh);
		for (int32 LODIndex = 0; LODIndex < FMath::Min(Loaded.LODEditorData.Num(), RenderData->LODEditorData.Num()); ++LODIndex)
		{
			TestEqual(FString::Printf(TEXT("Loaded LOD %d has the saved wedge map"), LODIndex), Loaded.LODEditorData[LODIndex].WedgeMap, RenderData->LODEditorData[LODIndex].WedgeMap);
		}
	}

	// A cook writes each streamed LOD's buffers through that LOD's editor bulk data, and leaves its flags as they were.
	if (const ITargetPlatform* TargetPlatform = GetTargetPlatformManagerRef().FindTargetPlatform(TEXT("Windows")))
	{
		// LODs only stream with r.MeshStreaming on and the mesh's LOD streaming enabled; the engine defaults
		// leave both off, so turn them on for this cook and put them back afterwards.
		IConsoleVariable* MeshStreaming = IConsoleManager::Get().FindConsoleVariable(TEXT("r.MeshStreaming"));
		UTEST_NOT_NULL(TEXT("r.MeshStreaming exists"), MeshStreaming);
		const int32 OldMeshStreaming = MeshStreaming->GetInt();
		MeshStreaming->Set(1, ECVF_SetByCode);
		ON_SCOPE_EXIT { MeshStreaming->Set(OldMeshStreaming, ECVF_SetByCode); };
		FProperty* LODStreamingProperty = FindFProperty<FProperty>(UStaticMesh::StaticClass(), TEXT("LODStreaming"));
		UTEST_NOT_NULL(TEXT("UStaticMesh has a LODStreaming property"), LODStreamingProperty);
		*LODStreamingProperty->ContainerPtrToValuePtr<EStaticMeshLODStreaming>(StaticMesh) = EStaticMeshLODStreaming::Enabled;

		FStaticMeshRenderData& PlatformRenderData = UStaticMesh::GetPlatformStaticMeshRenderData(StaticMesh, TargetPlatform);
		TArray<uint32> FlagsBefore;
		for (const FStaticMeshLODEditorData& EditorData : PlatformRenderData.LODEditorData)
		{
			FlagsBefore.Add(EditorData.BulkData.GetBulkDataFlags());
		}
		TArray<uint8> Bytes;
		SaveRenderData(PlatformRenderData, *StaticMesh, TargetPlatform, Bytes);
		TestTrue(TEXT("The cook writes the render data"), Bytes.Num() > 0);
		int32 NumStreamedLODs = 0;
		for (int32 LODIndex = 0; LODIndex < PlatformRenderData.LODEditorData.Num(); ++LODIndex)
		{
			const FByteBulkData& BulkData = PlatformRenderData.LODEditorData[LODIndex].BulkData;
			TestEqual(FString::Printf(TEXT("Cooked LOD %d keeps its bulk data flags"), LODIndex), (uint32)BulkData.GetBulkDataFlags(), FlagsBefore[LODIndex]);
			if (!PlatformRenderData.LODResources[LODIndex].bBuffersInlined)
			{
				++NumStreamedLODs;
				TestTrue(FString::Printf(TEXT("Cooked streamed LOD %d wrote its buffers through its editor bulk data"), LODIndex), BulkData.GetBulkDataSize() > 0);
			}
		}
		// The mesh streams its first LOD, so a Windows cook writes at least one LOD through its editor bulk data.
		TestTrue(TEXT("A cooked LOD streams, so the cook writes through the editor bulk data"), NumStreamedLODs > 0);
	}
	else
	{
		AddInfo(TEXT("No Windows target platform in this editor, so the cook isn't checked."));
	}

	// The legacy mesh utilities build fills the wedge map of a LOD it doesn't reduce.
	{
		IMeshUtilities& MeshUtilities = FModuleManager::Get().LoadModuleChecked<IMeshUtilities>(TEXT("MeshUtilities"));
		const ITargetPlatform* RunningPlatform = GetTargetPlatformManagerRef().GetRunningTargetPlatform();
		FStaticMeshRenderData UtilitiesRenderData;
		const bool bBuilt = MeshUtilities.BuildStaticMesh(UtilitiesRenderData, StaticMesh, RunningPlatform->GetStaticMeshLODSettings().GetLODGroup(StaticMesh->GetLODGroup()));
		if (TestTrue(TEXT("The mesh utilities build the mesh"), bBuilt) && TestTrue(TEXT("The mesh utilities build a LOD"), UtilitiesRenderData.LODEditorData.Num() > 0))
		{
			TestEqual(TEXT("The mesh utilities build LOD editor data for every LOD"), UtilitiesRenderData.LODEditorData.Num(), UtilitiesRenderData.LODResources.Num());
			TestTrue(TEXT("The mesh utilities fill the wedge map of LOD 0"), UtilitiesRenderData.LODEditorData[0].WedgeMap.Num() > 0);
		}
	}

	// Mesh paint moves a component's vertex colors onto the mesh through the wedge map. A distinct color per
	// vertex means only a wedge map lookup gives each vertex instance the color of its own vertex.
	{
		const TArray<int32> WedgeMap = RenderData->LODEditorData[0].WedgeMap;
		TArray<FColor> VertexColors;
		for (int32 VertexIndex = 0; VertexIndex < (int32)RenderData->LODResources[0].GetNumVertices(); ++VertexIndex)
		{
			VertexColors.Add(FColor(uint8(VertexIndex * 7), uint8(VertexIndex * 13), uint8(VertexIndex), 255));
		}
		UStaticMeshComponent* Component = NewObject<UStaticMeshComponent>(GetTransientPackage(), NAME_None, RF_Transient);
		Component->SetLODDataCount(1, 1);
		FStaticMeshComponentLODInfo& LODInfo = Component->LODData[0];
		LODInfo.OverrideVertexColors = new FColorVertexBuffer();
		LODInfo.OverrideVertexColors->InitFromColorArray(VertexColors);
		TestTrue(TEXT("Mesh paint propagates the colors"), MeshPaintHelpers::PropagateColorsToRawMesh(StaticMesh, 0, LODInfo));
		// The buffer was only filled on the CPU, never initialized as a render resource, so it is deleted directly.
		delete LODInfo.OverrideVertexColors;
		LODInfo.OverrideVertexColors = nullptr;

		FStaticMeshAttributes Attributes(*StaticMesh->GetPartial<FStaticMeshEditorData>().GetMeshDescription(0));
		const TVertexInstanceAttributesConstRef<FVector4f> Colors = Attributes.GetVertexInstanceColors();
		int32 VertexInstanceIndex = 0;
		int32 NumWrongColors = 0;
		for (const FVertexInstanceID VertexInstanceID : StaticMesh->GetPartial<FStaticMeshEditorData>().GetMeshDescription(0)->VertexInstances().GetElementIDs())
		{
			const int32 VertexIndex = WedgeMap[VertexInstanceIndex++];
			const FLinearColor Expected = (VertexIndex != INDEX_NONE) ? FLinearColor(VertexColors[VertexIndex]) : FLinearColor::White;
			NumWrongColors += Colors[VertexInstanceID].Equals(FVector4f(Expected), 1.e-6f) ? 0 : 1;
		}
		TestEqual(TEXT("Every vertex instance has the color of its render vertex"), NumWrongColors, 0);
	}

	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
