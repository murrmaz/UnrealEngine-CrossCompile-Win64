// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR
#include "Engine/StaticMesh.h"
#include "Engine/StaticMeshEditorExtension.h"
#include "Engine/StaticMeshSourceData.h"
#include "Interfaces/ITargetPlatform.h"
#include "Interfaces/ITargetPlatformManagerModule.h"
#include "Misc/DataValidation.h"
#include "RawMesh.h"
#include "Serialization/MemoryReader.h"
#include "Serialization/MemoryWriter.h"
#include "StaticMeshAttributes.h"
#include "StaticMeshDescription.h"
#include "StaticMeshEditorData.h"
#include "StaticMeshEngineData.h"
#include "StaticMeshLODGroup.h"
#include "UObject/AssetRegistryTagsContext.h"
#include "UObject/FortniteMainBranchObjectVersion.h"
#include "UObject/Package.h"
#include "UObject/ReleaseObjectVersion.h"
#include "UObject/RenderingObjectVersion.h"

namespace UE::Private::StaticMeshEditorExtensionTest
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

// A transient mesh with one material slot and no source models.
UStaticMesh* CreateEmptyMesh()
{
	UStaticMesh* Mesh = NewObject<UStaticMesh>(GetTransientPackage(), NAME_None, RF_Transient);
	Mesh->GetStaticMaterials().Add(FStaticMaterial(nullptr, SlotName, SlotName));
	return Mesh;
}

// A transient mesh with one source model holding the cube, set up through the partial. It doesn't generate light map UVs, so every UV
// channel can be removed.
UStaticMesh* CreateCubeMesh()
{
	UStaticMesh* Mesh = CreateEmptyMesh();
	FStaticMeshEditorData& EditorData = Mesh->GetPartial<FStaticMeshEditorData>();
	EditorData.SetNumSourceModels(1);
	EditorData.GetSourceModel(0).BuildSettings.bGenerateLightmapUVs = false;
	EditorData.CreateMeshDescription(0, MakeCube());
	UStaticMesh::FCommitMeshDescriptionParams CommitParams;
	CommitParams.bMarkPackageDirty = false;
	EditorData.CommitMeshDescription(0, CommitParams);
	return Mesh;
}

// A loading archive whose versions are older than the load fix-ups of the source models, or the current ones.
struct FVersionedReader
{
	TArray<uint8> Bytes;
	FMemoryReader Reader{Bytes};

	explicit FVersionedReader(bool bOld)
	{
		Reader.SetCustomVersion(FRenderingObjectVersion::GUID, bOld ? FRenderingObjectVersion::DistanceFieldSelfShadowBias - 1 : FRenderingObjectVersion::LatestVersion, TEXT("Rendering"));
		Reader.SetCustomVersion(FReleaseObjectVersion::GUID, bOld ? FReleaseObjectVersion::SpeedTreeBillboardSectionInfoFixup - 1 : FReleaseObjectVersion::LatestVersion, TEXT("Release"));
		Reader.SetCustomVersion(FFortniteMainBranchObjectVersion::GUID, bOld ? FFortniteMainBranchObjectVersion::FixedTangentTransformForNonuniformBuildScale - 1 : FFortniteMainBranchObjectVersion::LatestVersion, TEXT("FortniteMain"));
	}
};

} // namespace UE::Private::StaticMeshEditorExtensionTest

/**
 * The source model members of FStaticMeshEditorData: what one member changes the others see. Covers the source models, the hi-res source
 * model, their mesh descriptions, the UV channels, LOD streaming, and the members of FStaticMeshEngineData that games declare too.
 */
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FStaticMeshEditorDataSourceModelsTest, "Editor.Meshes.StaticMesh.EditorDataSourceModels", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FStaticMeshEditorDataSourceModelsTest::RunTest(const FString& Parameters)
{
	using namespace UE::Private::StaticMeshEditorExtensionTest;

	UStaticMesh* Mesh = CreateCubeMesh();
	FStaticMeshEditorData& EditorData = Mesh->GetPartial<FStaticMeshEditorData>();
	const FStaticMeshEditorData& ConstEditorData = EditorData;

	// Source models
	UTEST_EQUAL(TEXT("One source model"), EditorData.GetNumSourceModels(), 1);
	UTEST_TRUE(TEXT("IsSourceModelValid(0)"), EditorData.IsSourceModelValid(0));
	UTEST_FALSE(TEXT("IsSourceModelValid(1)"), EditorData.IsSourceModelValid(1));
	UTEST_TRUE(TEXT("GetSourceModel is an element of GetSourceModels"), &EditorData.GetSourceModel(0) == &EditorData.GetSourceModels()[0]);
	UTEST_TRUE(TEXT("const GetSourceModel is the same model"), &ConstEditorData.GetSourceModel(0) == &EditorData.GetSourceModel(0));

	EditorData.AddSourceModel();
	UTEST_EQUAL(TEXT("AddSourceModel adds a model"), EditorData.GetNumSourceModels(), 2);
	EditorData.RemoveSourceModel(1);
	UTEST_EQUAL(TEXT("RemoveSourceModel removes it"), EditorData.GetNumSourceModels(), 1);
	EditorData.SetNumSourceModels(2);
	UTEST_EQUAL(TEXT("SetNumSourceModels grows the models"), EditorData.GetNumSourceModels(), 2);
	EditorData.SetNumSourceModels(1);
	UTEST_EQUAL(TEXT("SetNumSourceModels shrinks them"), EditorData.GetNumSourceModels(), 1);

	// Mesh descriptions
	UTEST_TRUE(TEXT("IsMeshDescriptionValid"), EditorData.IsMeshDescriptionValid(0));
	FMeshDescription Cloned;
	UTEST_TRUE(TEXT("CloneMeshDescription"), EditorData.CloneMeshDescription(0, Cloned));
	UTEST_EQUAL(TEXT("The clone has the cube's polygons"), Cloned.Polygons().Num(), EditorData.GetMeshDescription(0)->Polygons().Num());
	EditorData.ModifyMeshDescription(0, false);
	EditorData.ModifyAllMeshDescriptions(false);
	UTEST_TRUE(TEXT("Modifying keeps the description"), EditorData.IsMeshDescriptionValid(0));
	EditorData.ClearMeshDescription(0);
	UTEST_TRUE(TEXT("GetMeshDescription loads a cleared description again"), EditorData.GetMeshDescription(0) != nullptr);
	EditorData.ClearMeshDescriptions();
	UTEST_TRUE(TEXT("GetMeshDescription loads all cleared descriptions again"), EditorData.GetMeshDescription(0) != nullptr);

	// UV channels
	const int32 NumUVChannels = EditorData.GetNumUVChannels(0);
	UTEST_TRUE(TEXT("AddUVChannel"), EditorData.AddUVChannel(0));
	UTEST_EQUAL(TEXT("The added channel counts"), EditorData.GetNumUVChannels(0), NumUVChannels + 1);
	UTEST_TRUE(TEXT("RemoveUVChannel"), EditorData.RemoveUVChannel(0, NumUVChannels));
	UTEST_EQUAL(TEXT("The removed channel doesn't"), EditorData.GetNumUVChannels(0), NumUVChannels);

	// Hi-res source model
	UTEST_TRUE(TEXT("const GetHiResSourceModel is the same model"), &ConstEditorData.GetHiResSourceModel() == &EditorData.GetHiResSourceModel());
	UTEST_FALSE(TEXT("No hi-res description yet"), EditorData.IsHiResMeshDescriptionValid());
	EditorData.CreateHiResMeshDescription(MakeCube());
	UStaticMesh::FCommitMeshDescriptionParams CommitParams;
	CommitParams.bMarkPackageDirty = false;
	EditorData.CommitHiResMeshDescription(CommitParams);
	UTEST_TRUE(TEXT("The committed hi-res description is valid"), EditorData.IsHiResMeshDescriptionValid());
	EditorData.ModifyHiResMeshDescription(false);
	UTEST_TRUE(TEXT("Modifying keeps the hi-res description"), EditorData.IsHiResMeshDescriptionValid());
	EditorData.ClearHiResMeshDescription();
	UTEST_TRUE(TEXT("GetHiResMeshDescription loads the cleared description again"), EditorData.GetHiResMeshDescription() != nullptr);

	// LOD streaming
	const ITargetPlatform* RunningPlatform = GetTargetPlatformManagerRef().GetRunningTargetPlatform();
	Mesh->NeverStream = true;
	UTEST_FALSE(TEXT("GetEnableLODStreaming: a mesh that never streams"), EditorData.GetEnableLODStreaming(RunningPlatform));
	Mesh->NeverStream = false;

	// FStaticMeshEngineData's members
	FStaticMeshEngineData& EngineData = Mesh->GetPartial<FStaticMeshEngineData>();
	UStaticMeshDescription* Description = EngineData.GetStaticMeshDescription(0);
	UTEST_NOT_NULL(TEXT("LOD 0 has a static mesh description"), Description);
	UTEST_TRUE(TEXT("GetStaticMeshDescription returns the source model's cached description"), Description == EditorData.GetSourceModel(0).GetCachedStaticMeshDescription());
	UTEST_TRUE(TEXT("GetStaticMeshDescription past the LODs is null"), EngineData.GetStaticMeshDescription(5) == nullptr);

	return true;
}

/**
 * FStaticMeshEditorData's hooks and the mesh's IStaticMeshEditorExtension, which UStaticMesh's own functions call: the load fix-ups of the
 * source models, the build memory estimate of the post load, the commit of BuildFromMeshDescriptions, the light map UV channels of
 * EnforceLightmapRestrictions, the description loading of SetMaterial, IsDataValid and the asset registry tags.
 */
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FStaticMeshEditorExtensionTest, "Editor.Meshes.StaticMesh.EditorExtension", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FStaticMeshEditorExtensionTest::RunTest(const FString& Parameters)
{
	using namespace UE::Private::StaticMeshEditorExtensionTest;

	UStaticMesh* Mesh = CreateCubeMesh();
	FStaticMeshEditorData& EditorData = Mesh->GetPartial<FStaticMeshEditorData>();
	IStaticMeshEditorExtension* Extension = Cast<IStaticMeshEditorExtension>(Mesh);
	UTEST_NOT_NULL(TEXT("The mesh has an editor extension"), Extension);

	UTEST_EQUAL(TEXT("The extension's memory estimate is the partial's"), Extension->GetBuildRequiredMemoryEstimate(), EditorData.GetBuildRequiredMemoryEstimate());

	// Light map UV channels: the cube's channel count, at most the maximum, and 1 without source models
	const int32 NumUVChannels = EditorData.GetNumUVChannels(0);
	UTEST_EQUAL(TEXT("The cube's UV channels"), Extension->GetNumLightmapUVChannels(4), FMath::Min(NumUVChannels, 4));
	UTEST_EQUAL(TEXT("At most the maximum"), Extension->GetNumLightmapUVChannels(1), 1);
	EditorData.AddUVChannel(0);
	EditorData.AddUVChannel(0);
	UTEST_EQUAL(TEXT("Added channels count"), Extension->GetNumLightmapUVChannels(4), FMath::Min(NumUVChannels + 2, 4));
	Mesh->GetPartial<FStaticMeshEngineData>().SetLightMapCoordinateIndex(3);
	Mesh->EnforceLightmapRestrictions(/*bUseRenderData*/ false);
	UTEST_EQUAL(TEXT("EnforceLightmapRestrictions clamps to the source models' channels"), Mesh->GetPartial<FStaticMeshEngineData>().GetLightMapCoordinateIndex(), FMath::Min(NumUVChannels + 2, 4) - 1);
	FMeshBuildSettings& BuildSettings = EditorData.GetSourceModel(0).BuildSettings;
	BuildSettings.bGenerateLightmapUVs = true;
	BuildSettings.DstLightmapIndex = NumUVChannels + 4;
	UTEST_EQUAL(TEXT("A generated light map channel counts"), Extension->GetNumLightmapUVChannels(16), FMath::Min(NumUVChannels + 5, 16));
	BuildSettings.bGenerateLightmapUVs = false;
	UStaticMesh* EmptyMesh = CreateEmptyMesh();
	UTEST_EQUAL(TEXT("No source models: one channel"), Cast<IStaticMeshEditorExtension>(EmptyMesh)->GetNumLightmapUVChannels(4), 1);

	// Loading the mesh descriptions
	EditorData.ClearMeshDescriptions();
	Extension->LoadMeshDescriptions();
	UTEST_TRUE(TEXT("LoadMeshDescriptions loads LOD 0's description"), EditorData.GetSourceModel(0).GetCachedMeshDescription() != nullptr);

	// The commit of BuildFromMeshDescriptions
	{
		UStaticMesh* BuiltMesh = CreateEmptyMesh();
		const FMeshDescription Cube = MakeCube();
		TArray<const FMeshDescription*> MeshDescriptions = { &Cube, &Cube, &Cube };
		FStaticMeshBuildMeshDescriptionsParams Params;
		Params.bMarkPackageDirty = false;
		Params.PerLODOverrides.SetNum(2);
		Params.PerLODOverrides[1].bUseFullPrecisionUVs = true;
		Cast<IStaticMeshEditorExtension>(BuiltMesh)->CommitMeshDescriptionsForBuild(MeshDescriptions, 2, Params);
		FStaticMeshEditorData& BuiltData = BuiltMesh->GetPartial<FStaticMeshEditorData>();
		UTEST_EQUAL(TEXT("CommitMeshDescriptionsForBuild makes NumLODs source models"), BuiltData.GetNumSourceModels(), 2);
		UTEST_TRUE(TEXT("LOD 1 has the committed description"), BuiltData.IsMeshDescriptionValid(1));
		UTEST_EQUAL(TEXT("LOD 1 has the cube"), BuiltData.GetMeshDescription(1)->Polygons().Num(), Cube.Polygons().Num());
		UTEST_TRUE(TEXT("LOD 1 takes its override"), BuiltData.GetSourceModel(1).BuildSettings.bUseFullPrecisionUVs);
		UTEST_FALSE(TEXT("LOD 0 keeps the default"), BuiltData.GetSourceModel(0).BuildSettings.bUseFullPrecisionUVs);
	}

	// IsDataValid: the source model checks are the partial's; a mesh without source models is invalid
	{
		FDataValidationContext EmptyContext;
		UTEST_EQUAL(TEXT("No source models: invalid"), EmptyMesh->IsDataValid(EmptyContext), EDataValidationResult::Invalid);
		UTEST_TRUE(TEXT("No source models: an error"), EmptyContext.GetNumErrors() > 0);
		FDataValidationContext CubeContext;
		UTEST_NOT_EQUAL(TEXT("The cube: not invalid"), Mesh->IsDataValid(CubeContext), EDataValidationResult::Invalid);
		UTEST_EQUAL(TEXT("The cube: no errors"), CubeContext.GetNumErrors(), 0u);

		// Outside build machines, an empty hi-res mesh description is an error
		UStaticMesh* EmptyHiResMesh = CreateCubeMesh();
		FStaticMeshEditorData& EmptyHiResData = EmptyHiResMesh->GetPartial<FStaticMeshEditorData>();
		EmptyHiResData.CreateHiResMeshDescription(FMeshDescription());
		UStaticMesh::FCommitMeshDescriptionParams EmptyCommitParams;
		EmptyCommitParams.bMarkPackageDirty = false;
		EmptyHiResData.CommitHiResMeshDescription(EmptyCommitParams);
		FDataValidationContext EmptyHiResContext;
		const EDataValidationResult EmptyHiResResult = EmptyHiResMesh->IsDataValid(EmptyHiResContext);
		UTEST_TRUE(TEXT("The empty hi-res description is committed"), EmptyHiResData.IsHiResMeshDescriptionValid());
		if (!GIsBuildMachine)
		{
			UTEST_EQUAL(TEXT("An empty hi-res description: invalid"), EmptyHiResResult, EDataValidationResult::Invalid);
		}
	}

	// Asset registry tags
	{
		FAssetRegistryTagsContextData TagsData(Mesh, EAssetRegistryTagsCaller::Uncategorized);
		Mesh->GetAssetRegistryTags(FAssetRegistryTagsContext(TagsData));
		const UObject::FAssetRegistryTag* HasHiResMesh = TagsData.Tags.Find(TEXT("HasHiResMesh"));
		const UObject::FAssetRegistryTag* MemoryEstimate = TagsData.Tags.Find(TEXT("BuildRequiredMemoryEstimate"));
		UTEST_NOT_NULL(TEXT("HasHiResMesh tag"), HasHiResMesh);
		UTEST_NOT_NULL(TEXT("BuildRequiredMemoryEstimate tag"), MemoryEstimate);
		UTEST_EQUAL(TEXT("HasHiResMesh value"), HasHiResMesh->Value, FString(TEXT("False")));
		UTEST_EQUAL(TEXT("BuildRequiredMemoryEstimate value"), MemoryEstimate->Value, FString::Printf(TEXT("%llu"), EditorData.GetBuildRequiredMemoryEstimate()));
	}

	// Load fix-ups, each from data older than its version, and none from current data
	{
		// Two LODs as an old SpeedTree saved them: a bias in LOD 0's build settings, a non-uniform build scale, and a billboard LOD that is a
		// raw mesh of quads with no section info, on the last material
		auto CreateSpeedTreeMesh = []()
		{
			UStaticMesh* SpeedTreeMesh = CreateCubeMesh();
			FStaticMeshEditorData& SpeedTreeData = SpeedTreeMesh->GetPartial<FStaticMeshEditorData>();
			SpeedTreeData.SetNumSourceModels(2);
			SpeedTreeData.GetSourceModel(0).BuildSettings.DistanceFieldBias_DEPRECATED = 0.5f;
			SpeedTreeData.GetSourceModel(1).BuildSettings.BuildScale3D = FVector(1.0, 2.0, 1.0);
			FRawMesh Billboard;
			Billboard.VertexPositions = { FVector3f(0, 0, 0), FVector3f(1, 0, 0), FVector3f(1, 1, 0), FVector3f(0, 1, 0) };
			SpeedTreeData.GetSourceModel(1).RawMeshBulkData->SaveRawMesh(Billboard);
			SpeedTreeMesh->GetStaticMaterials().Add(FStaticMaterial(nullptr, TEXT("Billboard"), TEXT("Billboard")));
			SpeedTreeMesh->GetSectionInfoMap().Remove(1, 0);
			SpeedTreeMesh->DistanceFieldSelfShadowBias = 0.0f;
			SpeedTreeMesh->SetLegacyTangentScaling(false);
			return SpeedTreeMesh;
		};
		UStaticMesh* OldMesh = CreateSpeedTreeMesh();
		UStaticMesh* NewMesh = CreateSpeedTreeMesh();

		FVersionedReader OldReader(/*bOld*/ true);
		Cast<IStaticMeshEditorExtension>(OldMesh)->FixUpLoadedSourceModels(OldReader.Reader, /*bHasSpeedTreeWind*/ true);
		UTEST_EQUAL(TEXT("Old data: the distance field bias comes from LOD 0"), OldMesh->DistanceFieldSelfShadowBias, 5.0f);
		UTEST_TRUE(TEXT("Old data: a non-uniform build scale keeps the legacy tangents"), OldMesh->GetLegacyTangentScaling());
		UTEST_TRUE(TEXT("Old data: the billboard LOD gets section info"), OldMesh->GetSectionInfoMap().IsValidSection(1, 0));
		UTEST_EQUAL(TEXT("Old data: the billboard takes the last material"), OldMesh->GetSectionInfoMap().Get(1, 0).MaterialIndex, OldMesh->GetStaticMaterials().Num() - 1);

		FVersionedReader NewReader(/*bOld*/ false);
		Cast<IStaticMeshEditorExtension>(NewMesh)->FixUpLoadedSourceModels(NewReader.Reader, /*bHasSpeedTreeWind*/ true);
		UTEST_EQUAL(TEXT("Current data: the bias stays"), NewMesh->DistanceFieldSelfShadowBias, 0.0f);
		UTEST_FALSE(TEXT("Current data: the tangents stay"), NewMesh->GetLegacyTangentScaling());
		UTEST_FALSE(TEXT("Current data: no section info is added"), NewMesh->GetSectionInfoMap().IsValidSection(1, 0));
	}

	return true;
}

/**
 * What the moved members do, through the partials: LOD groups, custom LODs, unused material slots, moving
 * the source models in and out, inserting and setting UV channels, and painting and removing vertex colors.
 */
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FStaticMeshEditorDataMembersTest, "Editor.Meshes.StaticMesh.EditorDataMembers", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FStaticMeshEditorDataMembersTest::RunTest(const FString& Parameters)
{
	using namespace UE::Private::StaticMeshEditorExtensionTest;

	// LOD groups: a display name per group, and a group sets the number of source models to its default
	{
		TArray<FName> Groups;
		TArray<FText> DisplayNames;
		FStaticMeshEditorData::GetLODGroups(Groups);
		FStaticMeshEditorData::GetLODGroupsDisplayNames(DisplayNames);
		UTEST_EQUAL(TEXT("A display name per LOD group"), DisplayNames.Num(), Groups.Num());

		const FName LargeProp(TEXT("LargeProp"));
		UTEST_TRUE(TEXT("The LargeProp LOD group exists"), Groups.Contains(LargeProp));
		{
			UStaticMesh* Mesh = CreateCubeMesh();
			const int32 DefaultNumLODs = GetTargetPlatformManagerRef().GetRunningTargetPlatform()->GetStaticMeshLODSettings().GetLODGroup(LargeProp).GetDefaultNumLODs();
			Mesh->GetPartial<FStaticMeshEditorData>().SetLODGroup(LargeProp, /*bRebuildImmediately*/ false, /*bAllowModify*/ false);
			UTEST_EQUAL(TEXT("SetLODGroup sets the group"), Mesh->GetLODGroup(), LargeProp);
			UTEST_EQUAL(TEXT("SetLODGroup sets the group's number of LODs"), Mesh->GetPartial<FStaticMeshEditorData>().GetNumSourceModels(), FMath::Max(DefaultNumLODs, 1));
		}
	}

	// A custom LOD copies another mesh's LOD 0 into a new source model.
	{
		UStaticMesh* Source = CreateCubeMesh();
		UStaticMesh* Mesh = CreateCubeMesh();
		UTEST_TRUE(TEXT("SetCustomLOD through the partial"), Mesh->GetPartial<FStaticMeshEngineData>().SetCustomLOD(Source, 1, TEXT("Cube.fbx")));
		FStaticMeshEditorData& EditorData = Mesh->GetPartial<FStaticMeshEditorData>();
		UTEST_EQUAL(TEXT("The custom LOD is added"), EditorData.GetNumSourceModels(), 2);
		UTEST_TRUE(TEXT("It has a mesh description"), EditorData.IsMeshDescriptionValid(1));
		UTEST_EQUAL(TEXT("It has the source's polygons"), EditorData.GetMeshDescription(1)->Polygons().Num(), Source->GetPartial<FStaticMeshEditorData>().GetMeshDescription(0)->Polygons().Num());
		UTEST_EQUAL(TEXT("It keeps the source file name"), EditorData.GetSourceModel(1).SourceImportFilename, FString(TEXT("Cube.fbx")));
	}

	// Unused trailing material slots are removed, up to the last used one
	{
		UStaticMesh* Mesh = CreateCubeMesh();
		FMeshSectionInfo Info;
		Info.MaterialIndex = 0;
		Mesh->GetSectionInfoMap().Set(0, 0, Info);
		Mesh->GetStaticMaterials().Add(FStaticMaterial(nullptr, TEXT("Unused"), TEXT("Unused")));
		FStaticMeshEditorData::RemoveUnusedMaterialSlots(Mesh);
		UTEST_EQUAL(TEXT("RemoveUnusedMaterialSlots removes the unused last slot"), Mesh->GetStaticMaterials().Num(), 1);
		UTEST_EQUAL(TEXT("It keeps the used one"), Mesh->GetStaticMaterials()[0].MaterialSlotName, SlotName);
	}

	// Moving the source models out and in
	{
		UStaticMesh* From = CreateCubeMesh();
		UStaticMesh* To = CreateEmptyMesh();
		FStaticMeshEditorData& FromData = From->GetPartial<FStaticMeshEditorData>();
		FStaticMeshEditorData& ToData = To->GetPartial<FStaticMeshEditorData>();
		TArray<FStaticMeshSourceModel> Models = FromData.MoveSourceModels();
		UTEST_EQUAL(TEXT("MoveSourceModels hands over the models"), Models.Num(), 1);
		UTEST_EQUAL(TEXT("and leaves none"), FromData.GetNumSourceModels(), 0);
		ToData.SetSourceModels(MoveTemp(Models));
		UTEST_EQUAL(TEXT("SetSourceModels takes them"), ToData.GetNumSourceModels(), 1);

		FStaticMeshSourceModel HiRes = ToData.MoveHiResSourceModel();
		UTEST_NOT_NULL(TEXT("MoveHiResSourceModel hands over its bulk data"), HiRes.StaticMeshDescriptionBulkData.Get());
		FromData.SetHiResSourceModel(MoveTemp(HiRes));
		UTEST_NOT_NULL(TEXT("SetHiResSourceModel takes it"), FromData.GetHiResSourceModel().StaticMeshDescriptionBulkData.Get());
	}

	// Inserting and setting a UV channel
	{
		UStaticMesh* Mesh = CreateCubeMesh();
		FStaticMeshEditorData& EditorData = Mesh->GetPartial<FStaticMeshEditorData>();
		const int32 NumUVChannels = EditorData.GetNumUVChannels(0);
		UTEST_TRUE(TEXT("InsertUVChannel"), EditorData.InsertUVChannel(0, 0));
		UTEST_EQUAL(TEXT("The inserted channel counts"), EditorData.GetNumUVChannels(0), NumUVChannels + 1);

		TMap<FVertexInstanceID, FVector2D> TexCoords;
		TMap<FVertexInstanceID, FVector2f> TexCoordsFloat;
		for (FVertexInstanceID VertexInstanceID : EditorData.GetMeshDescription(0)->VertexInstances().GetElementIDs())
		{
			TexCoords.Add(VertexInstanceID, FVector2D(0.25, 0.75));
			TexCoordsFloat.Add(VertexInstanceID, FVector2f(0.5f, 0.5f));
		}
		UTEST_TRUE(TEXT("SetUVChannel (FVector2D)"), EditorData.SetUVChannel(0, 0, TexCoords));
		const FVertexInstanceID First = TexCoords.CreateConstIterator()->Key;
		UTEST_EQUAL(TEXT("The channel has the coordinates"), FStaticMeshConstAttributes(*EditorData.GetMeshDescription(0)).GetVertexInstanceUVs().Get(First, 0), FVector2f(0.25f, 0.75f));
		UTEST_TRUE(TEXT("SetUVChannel (FVector2f)"), EditorData.SetUVChannel(0, 0, TexCoordsFloat));
		UTEST_EQUAL(TEXT("The channel has the new coordinates"), FStaticMeshConstAttributes(*EditorData.GetMeshDescription(0)).GetVertexInstanceUVs().Get(First, 0), FVector2f(0.5f, 0.5f));
	}

	// Paint vertex colors by position and read them back through the Engine partial.
	{
		UStaticMesh* Mesh = CreateCubeMesh();
		FStaticMeshEngineData& EngineData = Mesh->GetPartial<FStaticMeshEngineData>();
		// Input hashes serialize each position and color once, in first vertex-instance order.
		TArray<uint8> ExpectedBytes;
		FMemoryWriter Expected(ExpectedBytes);
		TMap<FVector3f, FColor> Painted;
		const FMeshDescription& Description = *Mesh->GetPartial<FStaticMeshEditorData>().GetMeshDescription(0);
		const TVertexAttributesConstRef<FVector3f> Positions = FStaticMeshConstAttributes(Description).GetVertexPositions();
		for (FVertexInstanceID Instance : Description.VertexInstances().GetElementIDs())
		{
			FVector3f Position = Positions[Description.GetVertexInstanceVertex(Instance)];
			if (!Painted.Contains(Position))
			{
				FColor Color = Painted.Num() % 2 == 0 ? FColor::Red : FColor::Blue;
				Painted.Add(Position, Color);
				Expected << Position << Color;
			}
		}
		UTEST_TRUE(TEXT("The cube has distinct painted positions"), Painted.Num() > 1);
		EngineData.SetVertexColorData(Painted);
		TMap<FVector3f, FColor> ReadBack;
		EngineData.GetVertexColorData(ReadBack);
		UTEST_EQUAL(TEXT("A color per painted position"), ReadBack.Num(), Painted.Num());
		TArray<uint8> ActualBytes;
		FMemoryWriter Actual(ActualBytes);
		for (TPair<FVector3f, FColor>& Pair : ReadBack)
		{
			Actual << Pair.Key << Pair.Value;
		}
		UTEST_EQUAL(TEXT("The painted positions and colors retain their input hash byte order"), ActualBytes, ExpectedBytes);

		EngineData.RemoveVertexColors();
		TMap<FVector3f, FColor> Removed;
		EngineData.GetVertexColorData(Removed);
		bool bAllWhite = Removed.Num() > 0;
		for (const TPair<FVector3f, FColor>& Pair : Removed)
		{
			bAllWhite &= Pair.Value == FColor::White;
		}
		UTEST_TRUE(TEXT("RemoveVertexColors makes them white"), bAllWhite);
	}

	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR
