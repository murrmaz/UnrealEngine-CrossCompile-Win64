// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "DistanceFieldAtlas.h"
#include "Engine/StaticMesh.h"
#include "Engine/StaticMeshSourceData.h"
#include "HAL/IConsoleManager.h"
#include "Interfaces/ITargetPlatform.h"
#include "Interfaces/ITargetPlatformManagerModule.h"
#include "MeshCardBuild.h"
#include "Misc/AutomationTest.h"
#include "Misc/ScopeExit.h"
#include "RawMesh.h"
#include "StaticMeshAttributes.h"
#include "StaticMeshCompiler.h"
#include "StaticMeshDescription.h"
#include "StaticMeshEditorData.h"
#include "StaticMeshEngineData.h"
#include "StaticMeshLODGroup.h"
#include "StaticMeshOperations.h"
#include "UObject/Package.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITORONLY_DATA

namespace UE::Private::StaticMeshSourceModelsTest
{

const FName SlotName(TEXT("Slot"));

// The mesh description of a cube of 100 units around the origin, with six polygons in one polygon group on the material slot SlotName.
FMeshDescription MakeCube()
{
	UStaticMeshDescription* StaticMeshDescription = UStaticMesh::CreateStaticMeshDescription();
	const FPolygonGroupID PolygonGroupID = StaticMeshDescription->CreatePolygonGroup();
	FPolygonID PolygonIDs[6];
	StaticMeshDescription->CreateCube(FVector::ZeroVector, FVector(50.0), PolygonGroupID,
		PolygonIDs[0], PolygonIDs[1], PolygonIDs[2], PolygonIDs[3], PolygonIDs[4], PolygonIDs[5]);
	FMeshDescription MeshDescription = StaticMeshDescription->GetMeshDescription();
	FStaticMeshAttributes(MeshDescription).GetPolygonGroupMaterialSlotNames()[PolygonGroupID] = SlotName;
	return MeshDescription;
}

// A transient mesh with one source model holding the cube, and one material slot for its polygon group.
UStaticMesh* CreateCubeMesh()
{
	UStaticMesh* Mesh = NewObject<UStaticMesh>(GetTransientPackage(), NAME_None, RF_Transient);
	Mesh->GetStaticMaterials().Add(FStaticMaterial(nullptr, SlotName, SlotName));
	FStaticMeshEditorData& EditorData = Mesh->GetPartial<FStaticMeshEditorData>();
	EditorData.SetNumSourceModels(1);
	EditorData.CreateMeshDescription(0, MakeCube());
	UStaticMesh::FCommitMeshDescriptionParams CommitParams;
	CommitParams.bMarkPackageDirty = false;
	EditorData.CommitMeshDescription(0, CommitParams);
	return Mesh;
}

int32 NumPolygons(const FMeshDescription* MeshDescription)
{
	return MeshDescription ? MeshDescription->Polygons().Num() : INDEX_NONE;
}

} // namespace UE::Private::StaticMeshSourceModelsTest

/**
 * The source model members of FStaticMeshEditorData: adding, removing and handing over source models and the hi-res source model, the mesh
 * descriptions of both (create, commit, get, clone, load, clear, modify), the build memory estimate, whether LODs can share static
 * lighting, and removing unused material slots.
 */
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FStaticMeshSourceModelsTest, "Editor.Meshes.StaticMesh.SourceModels", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FStaticMeshSourceModelsTest::RunTest(const FString& Parameters)
{
	using namespace UE::Private::StaticMeshSourceModelsTest;

	UStaticMesh::FCommitMeshDescriptionParams CommitParams;
	CommitParams.bMarkPackageDirty = false;

	UStaticMesh* Mesh = CreateCubeMesh();
	FStaticMeshEditorData& EditorData = Mesh->GetPartial<FStaticMeshEditorData>();
	UTEST_TRUE(TEXT("LOD 0 is a valid source model"), EditorData.IsSourceModelValid(0));
	UTEST_FALSE(TEXT("LOD 1 isn't"), EditorData.IsSourceModelValid(1));

	// A second LOD without a mesh description is generated from LOD 0, so the LODs can share static lighting
	EditorData.AddSourceModel();
	UTEST_EQUAL(TEXT("AddSourceModel adds a source model"), EditorData.GetNumSourceModels(), 2);
	UTEST_FALSE(TEXT("The added source model has no mesh description"), EditorData.IsMeshDescriptionValid(1));
	UTEST_TRUE(TEXT("LODs generated from LOD 0 can share static lighting"), EditorData.CanLODsShareStaticLighting());
	EditorData.CreateMeshDescription(1, MakeCube());
	EditorData.CommitMeshDescription(1, CommitParams);
	UTEST_TRUE(TEXT("The committed LOD 1 has a mesh description"), EditorData.IsMeshDescriptionValid(1));
	UTEST_FALSE(TEXT("LODs with their own mesh description can't share static lighting"), EditorData.CanLODsShareStaticLighting());

	FMeshDescription Clone;
	UTEST_TRUE(TEXT("CloneMeshDescription clones LOD 1"), EditorData.CloneMeshDescription(1, Clone));
	UTEST_EQUAL(TEXT("The clone has the cube's polygons"), Clone.Polygons().Num(), 6);
	UTEST_FALSE(TEXT("CloneMeshDescription fails past the last LOD"), EditorData.CloneMeshDescription(2, Clone));

	// Clearing drops the cached descriptions; the committed bulk data brings them back
	EditorData.ClearMeshDescription(1);
	UTEST_EQUAL(TEXT("GetMeshDescription loads LOD 1 again after ClearMeshDescription"), NumPolygons(EditorData.GetMeshDescription(1)), 6);
	EditorData.ClearMeshDescriptions();
	UTEST_EQUAL(TEXT("GetMeshDescription loads LOD 0 again after ClearMeshDescriptions"), NumPolygons(EditorData.GetMeshDescription(0)), 6);
	UTEST_NULL(TEXT("GetMeshDescription is null past the last LOD"), EditorData.GetMeshDescription(2));

	// Outside a transaction nothing records the bulk data
	UTEST_FALSE(TEXT("ModifyMeshDescription records nothing outside a transaction"), EditorData.ModifyMeshDescription(0, false));
	UTEST_FALSE(TEXT("ModifyAllMeshDescriptions records nothing outside a transaction"), EditorData.ModifyAllMeshDescriptions(false));

	// Removing LOD 0 moves LOD 1 down with its sections
	EditorData.GetSourceModel(1).ScreenSize.Default = 0.25f;
	FMeshSectionInfo SectionInfo;
	SectionInfo.MaterialIndex = 7;
	Mesh->GetSectionInfoMap().Set(1, 0, SectionInfo);
	EditorData.RemoveSourceModel(0);
	UTEST_EQUAL(TEXT("RemoveSourceModel removes a source model"), EditorData.GetNumSourceModels(), 1);
	UTEST_EQUAL(TEXT("LOD 1 moves down to LOD 0"), EditorData.GetSourceModel(0).ScreenSize.Default, 0.25f);
	UTEST_EQUAL(TEXT("Its sections move down with it"), Mesh->GetSectionInfoMap().Get(0, 0).MaterialIndex, 7);
	UTEST_EQUAL(TEXT("Its mesh description moves down with it"), NumPolygons(EditorData.GetMeshDescription(0)), 6);

	// The hi-res source model
	UTEST_FALSE(TEXT("A new mesh has no hi-res mesh description"), EditorData.IsHiResMeshDescriptionValid());
	EditorData.CreateHiResMeshDescription(MakeCube());
	EditorData.CommitHiResMeshDescription(CommitParams);
	UTEST_TRUE(TEXT("The committed hi-res mesh description is valid"), EditorData.IsHiResMeshDescriptionValid());
	UTEST_EQUAL(TEXT("GetHiResMeshDescription returns it"), NumPolygons(EditorData.GetHiResMeshDescription()), 6);
	FMeshDescription HiResClone;
	UTEST_TRUE(TEXT("CloneHiResMeshDescription clones it"), EditorData.CloneHiResMeshDescription(HiResClone));
	UTEST_EQUAL(TEXT("The hi-res clone has the cube's polygons"), HiResClone.Polygons().Num(), 6);
	FMeshDescription HiResLoaded;
	UTEST_TRUE(TEXT("LoadHiResMeshDescription loads it"), EditorData.LoadHiResMeshDescription(HiResLoaded));
	UTEST_EQUAL(TEXT("The loaded hi-res description has the cube's polygons"), HiResLoaded.Polygons().Num(), 6);
	EditorData.ClearHiResMeshDescription();
	UTEST_EQUAL(TEXT("GetHiResMeshDescription loads it again after ClearHiResMeshDescription"), NumPolygons(EditorData.GetHiResMeshDescription()), 6);
	UTEST_FALSE(TEXT("ModifyHiResMeshDescription records nothing outside a transaction"), EditorData.ModifyHiResMeshDescription(false));

	// The estimate is seven times the biggest bulk data
	const int64 BiggestBulkData = FMath::Max(EditorData.GetHiResSourceModel().GetMeshDescriptionBulkData()->GetBulkDataSize(),
		EditorData.GetSourceModel(0).GetMeshDescriptionBulkData()->GetBulkDataSize());
	UTEST_TRUE(TEXT("The committed descriptions have bulk data"), BiggestBulkData > 0);
	UTEST_EQUAL(TEXT("GetBuildRequiredMemoryEstimate is seven times the biggest bulk data"), EditorData.GetBuildRequiredMemoryEstimate(), BiggestBulkData * 7);

	// Handing the source models and the hi-res source model to another mesh
	UStaticMesh* Other = NewObject<UStaticMesh>(GetTransientPackage(), NAME_None, RF_Transient);
	FStaticMeshEditorData& OtherEditorData = Other->GetPartial<FStaticMeshEditorData>();
	OtherEditorData.SetSourceModels(EditorData.MoveSourceModels());
	OtherEditorData.SetHiResSourceModel(EditorData.MoveHiResSourceModel());
	UTEST_EQUAL(TEXT("MoveSourceModels leaves the mesh without source models"), EditorData.GetNumSourceModels(), 0);
	UTEST_EQUAL(TEXT("SetSourceModels gives the other mesh the source model"), OtherEditorData.GetNumSourceModels(), 1);
	UTEST_EQUAL(TEXT("The other mesh reads its mesh description"), NumPolygons(OtherEditorData.GetMeshDescription(0)), 6);
	UTEST_TRUE(TEXT("SetHiResSourceModel gives the other mesh the hi-res source model"), OtherEditorData.IsHiResMeshDescriptionValid());
	UTEST_EQUAL(TEXT("The other mesh reads its hi-res mesh description"), NumPolygons(OtherEditorData.GetHiResMeshDescription()), 6);

	// Removing unused material slots stops at the last used one
	UStaticMesh* Slots = CreateCubeMesh();
	Slots->GetStaticMaterials().Add(FStaticMaterial(nullptr, TEXT("Unused"), TEXT("Unused")));
	FMeshSectionInfo UsedSection;
	UsedSection.MaterialIndex = 0;
	Slots->GetSectionInfoMap().Set(0, 0, UsedSection);
	FStaticMeshEditorData::RemoveUnusedMaterialSlots(Slots);
	UTEST_EQUAL(TEXT("RemoveUnusedMaterialSlots removes the unused last slot"), Slots->GetStaticMaterials().Num(), 1);
	UTEST_EQUAL(TEXT("It keeps the used slot"), Slots->GetStaticMaterials()[0].MaterialSlotName, SlotName);

	return true;
}

/**
 * The UV channel edits of FStaticMeshEditorData: adding, inserting, setting and removing a channel of LOD 0, with the lightmap indices of the build
 * settings and the mesh following the inserted and removed channel.
 */
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FStaticMeshSourceModelUVChannelsTest, "Editor.Meshes.StaticMesh.SourceModelUVChannels", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FStaticMeshSourceModelUVChannelsTest::RunTest(const FString& Parameters)
{
	using namespace UE::Private::StaticMeshSourceModelsTest;

	UStaticMesh* Mesh = CreateCubeMesh();
	FStaticMeshEditorData& EditorData = Mesh->GetPartial<FStaticMeshEditorData>();
	FMeshBuildSettings& BuildSettings = EditorData.GetSourceModel(0).BuildSettings;
	BuildSettings.bGenerateLightmapUVs = false;
	BuildSettings.SrcLightmapIndex = 0;
	BuildSettings.DstLightmapIndex = 1;
	Mesh->GetPartial<FStaticMeshEngineData>().SetLightMapCoordinateIndex(1);

	const int32 NumChannels = EditorData.GetNumUVChannels(0);
	UTEST_TRUE(TEXT("The cube has a UV channel"), NumChannels > 0);
	UTEST_EQUAL(TEXT("GetNumUVChannels is 0 past the last LOD"), EditorData.GetNumUVChannels(1), 0);

	UTEST_TRUE(TEXT("AddUVChannel adds a channel"), EditorData.AddUVChannel(0));
	UTEST_EQUAL(TEXT("LOD 0 has one more channel"), EditorData.GetNumUVChannels(0), NumChannels + 1);

	UTEST_TRUE(TEXT("InsertUVChannel inserts a channel at 0"), EditorData.InsertUVChannel(0, 0));
	UTEST_EQUAL(TEXT("LOD 0 has two more channels"), EditorData.GetNumUVChannels(0), NumChannels + 2);
	UTEST_EQUAL(TEXT("The lightmap source index follows the inserted channel"), EditorData.GetSourceModel(0).BuildSettings.SrcLightmapIndex, 1);
	UTEST_EQUAL(TEXT("The lightmap destination index follows the inserted channel"), EditorData.GetSourceModel(0).BuildSettings.DstLightmapIndex, 2);
	UTEST_EQUAL(TEXT("The lightmap coordinate index follows the inserted channel"), Mesh->GetPartial<FStaticMeshEngineData>().GetLightMapCoordinateIndex(), 2);

	const FMeshDescription* MeshDescription = EditorData.GetMeshDescription(0);
	UTEST_NOT_NULL(TEXT("LOD 0 has a mesh description"), MeshDescription);
	TMap<FVertexInstanceID, FVector2f> TexCoords;
	for (const FVertexInstanceID VertexInstanceID : MeshDescription->VertexInstances().GetElementIDs())
	{
		TexCoords.Add(VertexInstanceID, FVector2f(0.5f, 0.25f));
	}
	UTEST_TRUE(TEXT("SetUVChannel sets channel 0 of every vertex instance"), EditorData.SetUVChannel(0, 0, TexCoords));
	{
		const FMeshDescription* Updated = EditorData.GetMeshDescription(0);
		FStaticMeshConstAttributes Attributes(*Updated);
		bool bAllSet = true;
		for (const FVertexInstanceID VertexInstanceID : Updated->VertexInstances().GetElementIDs())
		{
			bAllSet &= Attributes.GetVertexInstanceUVs().Get(VertexInstanceID, 0) == FVector2f(0.5f, 0.25f);
		}
		UTEST_TRUE(TEXT("Channel 0 holds the set coordinates"), bAllSet);
	}
	TMap<FVertexInstanceID, FVector2D> TooFew;
	UTEST_FALSE(TEXT("SetUVChannel refuses fewer coordinates than vertex instances"), EditorData.SetUVChannel(0, 0, TooFew));

	UTEST_TRUE(TEXT("RemoveUVChannel removes channel 0"), EditorData.RemoveUVChannel(0, 0));
	UTEST_EQUAL(TEXT("LOD 0 has one more channel than at the start"), EditorData.GetNumUVChannels(0), NumChannels + 1);
	UTEST_EQUAL(TEXT("The lightmap source index follows the removed channel"), EditorData.GetSourceModel(0).BuildSettings.SrcLightmapIndex, 0);
	UTEST_EQUAL(TEXT("The lightmap destination index follows the removed channel"), EditorData.GetSourceModel(0).BuildSettings.DstLightmapIndex, 1);
	UTEST_EQUAL(TEXT("The lightmap coordinate index follows the removed channel"), Mesh->GetPartial<FStaticMeshEngineData>().GetLightMapCoordinateIndex(), 1);
	return true;
}

/**
 * The vertex colors of LOD 0 by position: SetVertexColorData paints the positions it is given and white elsewhere, GetVertexColorData
 * reads them back, and RemoveVertexColors paints every LOD white.
 */
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FStaticMeshSourceModelVertexColorsTest, "Editor.Meshes.StaticMesh.SourceModelVertexColors", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FStaticMeshSourceModelVertexColorsTest::RunTest(const FString& Parameters)
{
	using namespace UE::Private::StaticMeshSourceModelsTest;

	UStaticMesh* Mesh = CreateCubeMesh();
	const FMeshDescription* MeshDescription = Mesh->GetPartial<FStaticMeshEditorData>().GetMeshDescription(0);
	UTEST_NOT_NULL(TEXT("LOD 0 has a mesh description"), MeshDescription);
	const FVector3f Painted = FStaticMeshConstAttributes(*MeshDescription).GetVertexPositions()[*MeshDescription->Vertices().GetElementIDs().CreateConstIterator()];

	TMap<FVector3f, FColor> Colors;
	Colors.Add(Painted, FColor::Red);
	Mesh->GetPartial<FStaticMeshEngineData>().SetVertexColorData(Colors);

	TMap<FVector3f, FColor> ReadBack;
	Mesh->GetPartial<FStaticMeshEngineData>().GetVertexColorData(ReadBack);
	UTEST_EQUAL(TEXT("GetVertexColorData has a color for each of the cube's corners"), ReadBack.Num(), 8);
	UTEST_TRUE(TEXT("The painted corner is red"), ReadBack.FindRef(Painted) == FColor::Red);
	int32 NumWhite = 0;
	for (const TPair<FVector3f, FColor>& Pair : ReadBack)
	{
		NumWhite += Pair.Value == FColor::White;
	}
	UTEST_EQUAL(TEXT("The other corners are white"), NumWhite, 7);

	Mesh->GetPartial<FStaticMeshEngineData>().RemoveVertexColors();
	Mesh->GetPartial<FStaticMeshEngineData>().GetVertexColorData(ReadBack);
	UTEST_TRUE(TEXT("RemoveVertexColors paints the painted corner white"), ReadBack.FindRef(Painted) == FColor::White);
	return true;
}

/**
 * The LOD group members of FStaticMeshEditorData: the group names of the running platform, SetLODGroup giving the mesh the group's LODs, reduction
 * settings and light map resolution, GetReductionSettings and IsReductionActive reading them through the group, SetCustomLOD importing
 * another mesh as a LOD, and GenerateLodsInPackage turning the group's reduced LODs into source models.
 */
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FStaticMeshSourceModelLODGroupTest, "Editor.Meshes.StaticMesh.SourceModelLODGroup", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FStaticMeshSourceModelLODGroupTest::RunTest(const FString& Parameters)
{
	using namespace UE::Private::StaticMeshSourceModelsTest;

	TArray<FName> GroupNames;
	FStaticMeshEditorData::GetLODGroups(GroupNames);
	TArray<FText> DisplayNames;
	FStaticMeshEditorData::GetLODGroupsDisplayNames(DisplayNames);
	UTEST_TRUE(TEXT("The running platform has LOD groups"), GroupNames.Num() > 0);
	UTEST_EQUAL(TEXT("Each LOD group has a display name"), DisplayNames.Num(), GroupNames.Num());

	const ITargetPlatform* RunningPlatform = GetTargetPlatformManagerRef().GetRunningTargetPlatform();
	UTEST_NOT_NULL(TEXT("There is a running platform"), RunningPlatform);
	const FStaticMeshLODSettings& LODSettings = RunningPlatform->GetStaticMeshLODSettings();
	FName GroupName = NAME_None;
	for (FName Name : GroupNames)
	{
		if (LODSettings.GetLODGroup(Name).GetDefaultNumLODs() > 1)
		{
			GroupName = Name;
			break;
		}
	}
	UTEST_NOT_EQUAL(TEXT("A LOD group has more than one LOD"), GroupName, FName(NAME_None));
	const FStaticMeshLODGroup& Group = LODSettings.GetLODGroup(GroupName);

	UStaticMesh* Mesh = CreateCubeMesh();
	FStaticMeshEditorData& EditorData = Mesh->GetPartial<FStaticMeshEditorData>();
	EditorData.SetLODGroup(GroupName, /*bRebuildImmediately*/ false);
	UTEST_EQUAL(TEXT("SetLODGroup sets the group"), Mesh->GetLODGroup(), GroupName);
	UTEST_EQUAL(TEXT("SetLODGroup gives the mesh the group's LODs"), EditorData.GetNumSourceModels(), Group.GetDefaultNumLODs());
	UTEST_EQUAL(TEXT("SetLODGroup gives the mesh the group's light map resolution"), Mesh->GetPartial<FStaticMeshEngineData>().GetLightMapResolution(), Group.GetDefaultLightMapResolution());
	for (int32 LODIndex = 0; LODIndex < EditorData.GetNumSourceModels(); ++LODIndex)
	{
		const FMeshReductionSettings& Settings = EditorData.GetSourceModel(LODIndex).ReductionSettings;
		TestEqual(FString::Printf(TEXT("LOD %d has the group's default reduction"), LODIndex), Settings.PercentTriangles, Group.GetDefaultSettings(LODIndex).PercentTriangles);
		TestEqual(FString::Printf(TEXT("GetReductionSettings applies the group to LOD %d"), LODIndex),
			EditorData.GetReductionSettings(LODIndex).PercentTriangles, Group.GetSettings(Settings, LODIndex).PercentTriangles);
	}
	UTEST_FALSE(TEXT("IsReductionActive is false past the last LOD"), EditorData.IsReductionActive(EditorData.GetNumSourceModels()));

	// GenerateLodsInPackage replaces the reduced LODs by source models and clears the group when the reduction ran
	const bool bLOD1Reduced = EditorData.IsReductionActive(1);
	{
		// GenerateLodsInPackage builds twice; an async second build can start while a distance field build of the first one reads the
		// render data off the game thread, which the mesh doesn't allow. Synchronous builds avoid that.
		IConsoleVariable* AsyncCompilation = IConsoleManager::Get().FindConsoleVariable(TEXT("Editor.AsyncStaticMeshCompilation"));
		UTEST_NOT_NULL(TEXT("The async static mesh compilation setting exists"), AsyncCompilation);
		const int32 SavedAsyncCompilation = AsyncCompilation->GetInt();
		const EConsoleVariableFlags SavedSetBy = EConsoleVariableFlags(AsyncCompilation->GetFlags() & ECVF_SetByMask);
		const EConsoleVariableFlags SetBy = EConsoleVariableFlags(FMath::Max<uint32>(SavedSetBy, ECVF_SetByCode));
		const IConsoleVariable::FSetContext TestContext(SetBy, TEXT("StaticMeshSourceModelLODGroupTest"));
		{
			// Unsetting the tag removes the entry the write added to the priority history (an existing entry of a single-value priority
			// keeps its own tag and only took the value); what is still different is set back
			ON_SCOPE_EXIT
			{
				AsyncCompilation->Unset(SetBy, TestContext.Tag);
				if (AsyncCompilation->GetInt() != SavedAsyncCompilation)
				{
					AsyncCompilation->Set(SavedAsyncCompilation, EConsoleVariableFlags(AsyncCompilation->GetFlags() & ECVF_SetByMask));
				}
				AsyncCompilation->SetFlags(EConsoleVariableFlags((AsyncCompilation->GetFlags() & ~ECVF_SetByMask) | SavedSetBy));
			};
			AsyncCompilation->Set(0, TestContext);
			UTEST_EQUAL(TEXT("Async static mesh compilation is off"), AsyncCompilation->GetInt(), 0);
			Mesh->GetPartial<FStaticMeshEngineData>().GenerateLodsInPackage();
		}
		UTEST_EQUAL(TEXT("The async compilation setting gets its value back"), AsyncCompilation->GetInt(), SavedAsyncCompilation);
		UTEST_EQUAL(TEXT("It gets its priority back"), uint32(AsyncCompilation->GetFlags() & ECVF_SetByMask), uint32(SavedSetBy));
	}
	if (Mesh->GetLODGroup() == NAME_None)
	{
		UTEST_TRUE(TEXT("GenerateLodsInPackage clears the group only for reduced LODs"), bLOD1Reduced);
		UTEST_TRUE(TEXT("The reduced LOD 1 became a source model with a mesh description"), EditorData.IsMeshDescriptionValid(1));
		UTEST_FALSE(TEXT("The generated LOD 1 isn't reduced again"), EditorData.IsReductionActive(1));
	}
	else
	{
		AddInfo(TEXT("The mesh reduction didn't reduce the cube, so GenerateLodsInPackage kept the group"));
		UTEST_EQUAL(TEXT("GenerateLodsInPackage keeps the group when nothing was reduced"), Mesh->GetLODGroup(), GroupName);
	}

	// SetCustomLOD imports another mesh's LOD 0 as LOD 1
	UStaticMesh* Source = CreateCubeMesh();
	UStaticMesh* Destination = CreateCubeMesh();
	FStaticMeshEditorData& DestinationEditorData = Destination->GetPartial<FStaticMeshEditorData>();
	UTEST_TRUE(TEXT("SetCustomLOD imports the source mesh"), Destination->GetPartial<FStaticMeshEngineData>().SetCustomLOD(Source, 1, TEXT("C:/Source/CubeLOD1.fbx")));
	UTEST_EQUAL(TEXT("It adds LOD 1"), DestinationEditorData.GetNumSourceModels(), 2);
	UTEST_EQUAL(TEXT("LOD 1 has the source mesh's description"), NumPolygons(DestinationEditorData.GetMeshDescription(1)), 6);
	UTEST_TRUE(TEXT("LOD 1 keeps the source file"), DestinationEditorData.GetSourceModel(1).SourceImportFilename.EndsWith(TEXT("CubeLOD1.fbx")));
	UTEST_FALSE(TEXT("LOD 1 isn't imported with the base mesh"), DestinationEditorData.GetSourceModel(1).bImportWithBaseMesh);
	UTEST_EQUAL(TEXT("The shared material slot isn't duplicated"), Destination->GetStaticMaterials().Num(), 1);
	return true;
}

/**
 * The legacy data conversions of FStaticMeshEditorData: a build turns a raw mesh in a source model into its mesh description, and the post load
 * of a mesh flagged as saved with LOD distances or LOD screen areas turns them into screen sizes.
 */
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FStaticMeshSourceModelLegacyDataTest, "Editor.Meshes.StaticMesh.SourceModelLegacyData", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FStaticMeshSourceModelLegacyDataTest::RunTest(const FString& Parameters)
{
	using namespace UE::Private::StaticMeshSourceModelsTest;

	// A build also queues distance field and mesh card builds that read the render data; they finish before the mesh changes again.
	auto FinishWork = [](UStaticMesh* Mesh)
	{
		FStaticMeshCompilingManager::Get().FinishCompilation({ Mesh });
		if (GDistanceFieldAsyncQueue)
		{
			GDistanceFieldAsyncQueue->BlockUntilBuildComplete(Mesh, /*bWarnIfBlocked*/ false);
		}
		if (GCardRepresentationAsyncQueue)
		{
			GCardRepresentationAsyncQueue->BlockUntilBuildComplete(Mesh, /*bWarnIfBlocked*/ false);
		}
	};
	auto BuildAndWait = [&FinishWork](UStaticMesh* Mesh)
	{
		Mesh->Build(/*bInSilent*/ true);
		FinishWork(Mesh);
	};
	auto PostLoadAndWait = [&FinishWork](UStaticMesh* Mesh)
	{
		Mesh->SetFlags(RF_NeedPostLoad);
		Mesh->ConditionalPostLoad();
		FinishWork(Mesh);
	};

	// Raw mesh source data
	{
		const FMeshDescription Cube = MakeCube();
		FRawMesh RawCube;
		TMap<FName, int32> MaterialMap;
		MaterialMap.Add(SlotName, 0);
		FStaticMeshOperations::ConvertToRawMesh(Cube, RawCube, MaterialMap);
		UTEST_TRUE(TEXT("The cube converts to a valid raw mesh"), RawCube.IsValid());

		UStaticMesh* Mesh = NewObject<UStaticMesh>(GetTransientPackage(), NAME_None, RF_Transient);
		Mesh->GetStaticMaterials().Add(FStaticMaterial(nullptr, SlotName, SlotName));
		FStaticMeshEditorData& EditorData = Mesh->GetPartial<FStaticMeshEditorData>();
		EditorData.SetNumSourceModels(1);
		EditorData.GetSourceModel(0).RawMeshBulkData->SaveRawMesh(RawCube);
		UTEST_FALSE(TEXT("The source model holds the raw mesh"), EditorData.GetSourceModel(0).RawMeshBulkData->IsEmpty());

		BuildAndWait(Mesh);
		UTEST_TRUE(TEXT("The build drops the raw mesh"), EditorData.GetSourceModel(0).RawMeshBulkData->IsEmpty());
		UTEST_TRUE(TEXT("It converts the raw mesh into a mesh description"), EditorData.IsMeshDescriptionValid(0));
		const FMeshDescription* Converted = EditorData.GetMeshDescription(0);
		UTEST_NOT_NULL(TEXT("The converted mesh description loads"), Converted);
		UTEST_EQUAL(TEXT("It has the cube's triangles"), Converted->Triangles().Num(), Cube.Triangles().Num());
	}

	UStaticMesh* Mesh = CreateCubeMesh();
	FStaticMeshEditorData& EditorData = Mesh->GetPartial<FStaticMeshEditorData>();
	EditorData.AddSourceModel();
	BuildAndWait(Mesh);
	UTEST_EQUAL(TEXT("The built mesh has two LODs"), EditorData.GetNumSourceModels(), 2);

	// LOD distances: LOD 0, with no distance, is always shown; LOD 1 gets the fraction of the screen the bounds cover at its distance
	// At 1000 units the cube's bounds sphere (radius about 87) covers about 1% of a 1920x1080 screen with a 90 degree field of view
	EditorData.GetSourceModel(0).LODDistance_DEPRECATED = 0.0f;
	EditorData.GetSourceModel(1).LODDistance_DEPRECATED = 1000.0f;
	EditorData.GetSourceModel(0).ScreenSize.Default = 0.5f;
	EditorData.GetSourceModel(1).ScreenSize.Default = 0.5f;
	Mesh->SetRequiresLODDistanceConversion(true);
	PostLoadAndWait(Mesh);
	Mesh->SetRequiresLODDistanceConversion(false);
	UTEST_EQUAL(TEXT("The post load gives LOD 0 the screen size 1"), EditorData.GetSourceModel(0).ScreenSize.Default, 1.0f);
	const float DistanceScreenSize = EditorData.GetSourceModel(1).ScreenSize.Default;
	UTEST_TRUE(TEXT("It gives LOD 1 the screen fraction its bounds cover at its distance"), DistanceScreenSize > 0.005f && DistanceScreenSize < 0.02f);
	// LOD screen areas: an area fraction becomes the resolution-independent screen size of the same bounds
	const float ScreenArea = 0.1f;
	EditorData.GetSourceModel(0).ScreenSize.Default = 0.0f;
	EditorData.GetSourceModel(1).ScreenSize.Default = ScreenArea;
	Mesh->SetRequiresLODScreenSizeConversion(true);
	PostLoadAndWait(Mesh);
	Mesh->SetRequiresLODScreenSizeConversion(false);
	UTEST_EQUAL(TEXT("The post load gives LOD 0, with no screen area, the screen size 1"), EditorData.GetSourceModel(0).ScreenSize.Default, 1.0f);
	const float AreaScreenSize = EditorData.GetSourceModel(1).ScreenSize.Default;
	UTEST_TRUE(TEXT("It converts the screen area of LOD 1 into a screen size"), AreaScreenSize > 0.0f && AreaScreenSize <= 1.0f && AreaScreenSize != ScreenArea);

	// A mesh with one LOD always shows it
	UStaticMesh* SingleLODMesh = CreateCubeMesh();
	FStaticMeshEditorData& SingleLODEditorData = SingleLODMesh->GetPartial<FStaticMeshEditorData>();
	BuildAndWait(SingleLODMesh);
	SingleLODEditorData.GetSourceModel(0).ScreenSize.Default = 0.5f;
	SingleLODMesh->SetRequiresLODScreenSizeConversion(true);
	PostLoadAndWait(SingleLODMesh);
	SingleLODMesh->SetRequiresLODScreenSizeConversion(false);
	UTEST_EQUAL(TEXT("The post load gives the only LOD the screen size 1"), SingleLODEditorData.GetSourceModel(0).ScreenSize.Default, 1.0f);

	SingleLODEditorData.GetSourceModel(0).ScreenSize.Default = 0.5f;
	SingleLODEditorData.GetSourceModel(0).LODDistance_DEPRECATED = 1000.0f;
	SingleLODMesh->SetRequiresLODDistanceConversion(true);
	PostLoadAndWait(SingleLODMesh);
	SingleLODMesh->SetRequiresLODDistanceConversion(false);
	UTEST_EQUAL(TEXT("The post load of LOD distances gives the only LOD the screen size 1"), SingleLODEditorData.GetSourceModel(0).ScreenSize.Default, 1.0f);
	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS && WITH_EDITORONLY_DATA
