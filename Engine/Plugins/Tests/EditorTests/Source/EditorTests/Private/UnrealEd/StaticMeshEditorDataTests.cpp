// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "EditorFramework/AssetImportData.h"
#include "EditorFramework/ThumbnailInfo.h"
#include "Engine/MeshBuildSettings.h"
#include "Engine/StaticMesh.h"
#include "Engine/StaticMeshDescriptionBulkData.h"
#include "Engine/StaticMeshExtension.h"
#include "Engine/StaticMeshSourceData.h"
#include "HAL/FileManager.h"
#include "Interfaces/ITargetPlatform.h"
#include "Interfaces/ITargetPlatformManagerModule.h"
#include "Misc/AutomationTest.h"
#include "Misc/ConfigCacheIni.h"
#include "Misc/PackageName.h"
#include "Serialization/CookedPropertyOrder.h"
#include "StaticMeshDescription.h"
#include "StaticMeshEditorData.h"
#include "StaticMeshEngineData.h"
#include "StaticMeshLODGroup.h"
#include "UObject/LinkerLoad.h"
#include "UObject/Package.h"
#include "UObject/SavePackage.h"
#include "UObject/UnrealType.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITORONLY_DATA

namespace UE::Private::StaticMeshEditorDataTest
{

// A cube with a set screen size on its source model and its hi-res source model, a source file in its import data and a thumbnail info, so
// that building it succeeds and each member of the editor data has a value to keep.
UStaticMesh* CreateMesh(UObject* Outer, FName Name, EObjectFlags Flags)
{
	UStaticMesh* Mesh = NewObject<UStaticMesh>(Outer, Name, Flags);
	FStaticMeshEditorData& EditorData = Mesh->GetPartial<FStaticMeshEditorData>();
	EditorData.SetNumSourceModels(1);
	UStaticMeshDescription* StaticMeshDescription = UStaticMesh::CreateStaticMeshDescription();
	const FPolygonGroupID PolygonGroupID = StaticMeshDescription->CreatePolygonGroup();
	FPolygonID PolygonIDs[6];
	StaticMeshDescription->CreateCube(FVector::ZeroVector, FVector(50.0), PolygonGroupID,
		PolygonIDs[0], PolygonIDs[1], PolygonIDs[2], PolygonIDs[3], PolygonIDs[4], PolygonIDs[5]);
	*EditorData.CreateMeshDescription(0) = StaticMeshDescription->GetMeshDescription();
	UStaticMesh::FCommitMeshDescriptionParams CommitParams;
	CommitParams.bMarkPackageDirty = false;
	EditorData.CommitMeshDescription(0, CommitParams);
	EditorData.GetSourceModel(0).ScreenSize = 0.5f;
	EditorData.GetHiResSourceModel().ScreenSize = 0.75f;
	Mesh->GetPartial<FStaticMeshEngineData>().GetAssetImportData()->UpdateFilenameOnly(TEXT("C:/Source/Cube.fbx"));
	Mesh->GetPartial<FStaticMeshEngineData>().SetThumbnailInfo(NewObject<UThumbnailInfo>(Mesh));
	return Mesh;
}

} // namespace UE::Private::StaticMeshEditorDataTest

/**
 * The editor-only data of UStaticMesh that is in Engine partials: the source models and the hi-res source model in the editor data,
 * the import data and the thumbnail info in the Engine data. Each is a property of UStaticMesh found by its name, at the member the
 * accessors return; the accessors read and write it; the member-name helpers name the property; [CookedPropertyOrder], where it moves
 * them, puts each before the property it names; and saving the mesh to a package and loading it again keeps them.
 */
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FStaticMeshEditorDataTest, "Editor.Meshes.StaticMesh.EditorData", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FStaticMeshEditorDataTest::RunTest(const FString& Parameters)
{
	using namespace UE::Private::StaticMeshEditorDataTest;

	UStaticMesh* Mesh = CreateMesh(GetTransientPackage(), NAME_None, RF_Transient);
	UAssetImportData* ImportData = NewObject<UAssetImportData>(Mesh);
	Mesh->GetPartial<FStaticMeshEngineData>().SetAssetImportData(ImportData);
	UTEST_TRUE(TEXT("SetAssetImportData sets the import data"), Mesh->GetPartial<FStaticMeshEngineData>().GetAssetImportData() == ImportData);
	UThumbnailInfo* ThumbnailInfo = NewObject<UThumbnailInfo>(Mesh);
	Mesh->GetPartial<FStaticMeshEngineData>().SetThumbnailInfo(ThumbnailInfo);
	UTEST_TRUE(TEXT("SetThumbnailInfo sets the thumbnail info"), Mesh->GetPartial<FStaticMeshEngineData>().GetThumbnailInfo() == ThumbnailInfo);

	// The import data and the thumbnail info are members of the Engine data partial.
	FStaticMeshEngineData& EngineData = Mesh->GetPartial<FStaticMeshEngineData>();
	UTEST_TRUE(TEXT("The import data is the Engine data's"), EngineData.AssetImportData == ImportData);
	UTEST_TRUE(TEXT("The thumbnail info is the Engine data's"), EngineData.ThumbnailInfo == ThumbnailInfo);

	// Each member is the class's property of its own name, so tagged loads find it.
	const UClass* Class = UStaticMesh::StaticClass();
	const struct
	{
		const TCHAR* Name;
		const void* Member;
	} Members[] =
	{
		{ TEXT("SourceModels"), &Mesh->GetPartial<FStaticMeshEditorData>().GetSourceModels() },
		{ TEXT("HiResSourceModel"), &Mesh->GetPartial<FStaticMeshEditorData>().GetHiResSourceModel() },
		{ TEXT("AssetImportData"), &EngineData.AssetImportData },
		{ TEXT("ThumbnailInfo"), &EngineData.ThumbnailInfo },
	};
	for (const auto& Member : Members)
	{
		const FProperty* Property = FindFProperty<FProperty>(Class, Member.Name);
		if (!TestNotNull(FString::Printf(TEXT("UStaticMesh has the property %s"), Member.Name), Property))
		{
			continue;
		}
		TestTrue(FString::Printf(TEXT("%s is a property of UStaticMesh"), Member.Name), Property->GetOwnerStruct() == Class);
		TestTrue(FString::Printf(TEXT("%s is editor-only"), Member.Name), Property->IsEditorOnlyProperty());
		if (Member.Member)
		{
			TestTrue(FString::Printf(TEXT("%s is at the member the accessor returns"), Member.Name), Property->ContainerPtrToValuePtr<void>(Mesh) == Member.Member);
		}
	}

	const FObjectProperty* ImportDataProperty = FindFProperty<FObjectProperty>(Class, FStaticMeshEngineData::GetAssetImportDataMemberName());
	UTEST_NOT_NULL(TEXT("GetAssetImportDataMemberName names the import data property"), ImportDataProperty);
	UTEST_TRUE(TEXT("The import data property holds the import data"), ImportDataProperty->GetObjectPropertyValue_InContainer(Mesh) == ImportData);
	UTEST_TRUE(TEXT("The import data property is instanced and editable"), ImportDataProperty->HasAllPropertyFlags(CPF_InstancedReference | CPF_Edit));
	UTEST_FALSE(TEXT("The import data property is public"), ImportDataProperty->HasAnyPropertyFlags(CPF_NativeAccessSpecifierPrivate | CPF_NativeAccessSpecifierProtected));
	const FObjectProperty* ThumbnailInfoProperty = FindFProperty<FObjectProperty>(Class, FStaticMeshEngineData::GetThumbnailInfoMemberName());
	UTEST_NOT_NULL(TEXT("GetThumbnailInfoMemberName names the thumbnail info property"), ThumbnailInfoProperty);
	UTEST_TRUE(TEXT("The thumbnail info property holds the thumbnail info"), ThumbnailInfoProperty->GetObjectPropertyValue_InContainer(Mesh) == ThumbnailInfo);
	UTEST_FALSE(TEXT("The thumbnail info property is public"), ThumbnailInfoProperty->HasAnyPropertyFlags(CPF_NativeAccessSpecifierPrivate | CPF_NativeAccessSpecifierProtected));
	UTEST_TRUE(TEXT("UStaticMesh has instanced references"), Class->HasAnyClassFlags(CLASS_HasInstancedReference));

	// The [CookedPropertyOrder] lines for them, the same as in FortniteGame/Config/DefaultEngine.ini, put each back before the property that
	// followed it in the order with editor-only properties, which unversioned saves that keep editor data use.
	{
		const TCHAR* Section = TEXT("CookedPropertyOrder");
		TArray<FString> SavedLines;
		GConfig->GetArray(Section, TEXT("Move"), SavedLines, GEngineIni);
		TArray<FString> Lines = SavedLines;
		Lines.Add(TEXT("(Struct=/Script/Engine.StaticMesh,Property=SourceModels,Before=SectionInfoMap)"));
		Lines.Add(TEXT("(Struct=/Script/Engine.StaticMesh,Property=HiResSourceModel,Before=SectionInfoMap)"));
		Lines.Add(TEXT("(Struct=/Script/Engine.StaticMesh,Property=AssetImportData,Before=SourceFilePath)"));
		Lines.Add(TEXT("(Struct=/Script/Engine.StaticMesh,Property=ThumbnailInfo,Before=EditorCameraPosition)"));
		GConfig->SetArray(Section, TEXT("Move"), Lines, GEngineIni);
		UE::CookedPropertyOrder::ResetForTest();

		TArray<FProperty*> EditorOrder;
		const bool bMoved = UE::CookedPropertyOrder::GetPropertyOrder(Class, /*bSkipEditorOnly*/ false, EditorOrder);
		TArray<FProperty*> GameOrder;
		UE::CookedPropertyOrder::GetPropertyOrder(Class, /*bSkipEditorOnly*/ true, GameOrder);

		GConfig->SetArray(Section, TEXT("Move"), SavedLines, GEngineIni);
		UE::CookedPropertyOrder::ResetForTest();

		UTEST_TRUE(TEXT("The lines move properties of UStaticMesh"), bMoved);
		const auto IndexOf = [&EditorOrder](const TCHAR* Name)
		{
			return EditorOrder.IndexOfByPredicate([Name](const FProperty* Property) { return Property->GetFName() == Name; });
		};
		const TCHAR* Pairs[][2] =
		{
			{ TEXT("SourceModels"), TEXT("HiResSourceModel") },
			{ TEXT("HiResSourceModel"), TEXT("SectionInfoMap") },
			{ TEXT("AssetImportData"), TEXT("SourceFilePath") },
			{ TEXT("ThumbnailInfo"), TEXT("EditorCameraPosition") },
		};
		for (const auto& Pair : Pairs)
		{
			const int32 Index = IndexOf(Pair[0]);
			TestTrue(FString::Printf(TEXT("The editor order has %s right before %s"), Pair[0], Pair[1]), Index != INDEX_NONE && Index + 1 == IndexOf(Pair[1]));
			TestFalse(FString::Printf(TEXT("The game order leaves %s out"), Pair[0]),
				GameOrder.ContainsByPredicate([Name = Pair[0]](const FProperty* Property) { return Property->GetFName() == Name; }));
		}
	}

	// Saving the mesh to a package and loading it again keeps the editor data.
	const FString PackageName = FString::Printf(TEXT("/Temp/StaticMeshEditorDataTest_%s"), *FGuid::NewGuid().ToString(EGuidFormats::Digits));
	const FString Filename = FPackageName::LongPackageNameToFilename(PackageName, FPackageName::GetAssetPackageExtension());
	UPackage* Package = CreatePackage(*PackageName);
	UStaticMesh* SavedMesh = CreateMesh(Package, TEXT("Mesh"), RF_Public | RF_Standalone);
	UAssetImportData* SavedImportData = SavedMesh->GetPartial<FStaticMeshEngineData>().GetAssetImportData();
	FSavePackageArgs SaveArgs;
	SaveArgs.TopLevelFlags = RF_Standalone;
	SaveArgs.SaveFlags = SAVE_NoError;
	const bool bSaved = UPackage::SavePackage(Package, SavedMesh, *Filename, SaveArgs);

	// Move the saved package out of the way, so that loading reads the file.
	SavedMesh->ClearFlags(RF_Standalone);
	ResetLoaders(Package);
	Package->Rename(*MakeUniqueObjectName(nullptr, UPackage::StaticClass(), TEXT("StaticMeshEditorDataTestSaved")).ToString(), nullptr, REN_DontCreateRedirectors | REN_NonTransactional);

	UPackage* LoadedPackage = bSaved ? LoadPackage(nullptr, *PackageName, LOAD_None) : nullptr;
	UStaticMesh* LoadedMesh = LoadedPackage ? FindObject<UStaticMesh>(LoadedPackage, TEXT("Mesh")) : nullptr;
	if (LoadedMesh)
	{
		LoadedMesh->ClearFlags(RF_Standalone);
		ResetLoaders(LoadedPackage);
	}
	IFileManager::Get().Delete(*Filename);

	UTEST_TRUE(TEXT("The mesh is saved"), bSaved);
	if (!LoadedMesh)
	{
		AddError(TEXT("The mesh is loaded"));
		return false;
	}
	UTEST_TRUE(TEXT("The loaded mesh is another object"), LoadedMesh != SavedMesh);
	FStaticMeshEditorData& LoadedEditorData = LoadedMesh->GetPartial<FStaticMeshEditorData>();
	UTEST_EQUAL(TEXT("The loaded mesh has the source model"), LoadedEditorData.GetNumSourceModels(), 1);
	UTEST_EQUAL(TEXT("The loaded source model has its screen size"), LoadedEditorData.GetSourceModel(0).ScreenSize.Default, 0.5f);
	UTEST_TRUE(TEXT("The loaded source model has its mesh description"), LoadedEditorData.IsMeshDescriptionValid(0));
	UTEST_TRUE(TEXT("The loaded source model's bulk data is its own"), LoadedEditorData.GetSourceModel(0).StaticMeshDescriptionBulkData && LoadedEditorData.GetSourceModel(0).StaticMeshDescriptionBulkData->GetOuter() == LoadedMesh);
	UTEST_EQUAL(TEXT("The loaded hi-res source model has its screen size"), LoadedEditorData.GetHiResSourceModel().ScreenSize.Default, 0.75f);
	UAssetImportData* LoadedImportData = LoadedMesh->GetPartial<FStaticMeshEngineData>().GetAssetImportData();
	if (!LoadedImportData)
	{
		AddError(TEXT("The loaded mesh has import data"));
		return false;
	}
	UTEST_TRUE(TEXT("The loaded import data is the loaded mesh's own"), LoadedImportData != SavedImportData && LoadedImportData->GetOuter() == LoadedMesh);
	UTEST_EQUAL(TEXT("The loaded import data has the source file"), FPaths::GetCleanFilename(LoadedImportData->GetFirstFilename()), FString(TEXT("Cube.fbx")));
	UTEST_TRUE(TEXT("The loaded thumbnail info is the loaded mesh's own"), LoadedMesh->GetPartial<FStaticMeshEngineData>().GetThumbnailInfo() && LoadedMesh->GetPartial<FStaticMeshEngineData>().GetThumbnailInfo()->GetOuter() == LoadedMesh);

	// Duplicating the mesh instances the import data and thumbnail info into the duplicate.
	UStaticMesh* Duplicate = DuplicateObject<UStaticMesh>(Mesh, GetTransientPackage());
	UTEST_EQUAL(TEXT("The duplicate has the source model"), Duplicate->GetPartial<FStaticMeshEditorData>().GetNumSourceModels(), 1);
	UTEST_TRUE(TEXT("The duplicate's source model has its mesh description"), Duplicate->GetPartial<FStaticMeshEditorData>().IsMeshDescriptionValid(0));
	UTEST_TRUE(TEXT("The duplicate's import data is its own"), Duplicate->GetPartial<FStaticMeshEngineData>().GetAssetImportData() && Duplicate->GetPartial<FStaticMeshEngineData>().GetAssetImportData() != ImportData && Duplicate->GetPartial<FStaticMeshEngineData>().GetAssetImportData()->GetOuter() == Duplicate);
	UTEST_TRUE(TEXT("The duplicate's thumbnail info is its own"), Duplicate->GetPartial<FStaticMeshEngineData>().GetThumbnailInfo() && Duplicate->GetPartial<FStaticMeshEngineData>().GetThumbnailInfo() != ThumbnailInfo && Duplicate->GetPartial<FStaticMeshEngineData>().GetThumbnailInfo()->GetOuter() == Duplicate);

	return true;
}

#if WITH_EDITOR

/**
 * The source model types outside Engine: FStaticMeshSourceModel and the editor data partial in MeshBuild, its bulk data class and build
 * settings in RenderAssets. Each keeps its /Script/Engine path, which saved meshes, Blueprints and pins name, and UStaticMesh's properties
 * are bound to them. The bulk data class preallocates its transient mesh description. SetLODGroup gives the mesh its group's light map
 * resolution through the mesh's IStaticMeshExtension, the RenderAssets interface that the Engine data partial implements.
 */
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FStaticMeshSourceModelTypesTest, "Editor.Meshes.StaticMesh.SourceModelTypes", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FStaticMeshSourceModelTypesTest::RunTest(const FString& Parameters)
{
	const UScriptStruct* SourceModelStruct = FStaticMeshSourceModel::StaticStruct();
	const UScriptStruct* BuildSettingsStruct = FMeshBuildSettings::StaticStruct();
	const UClass* BulkDataClass = UStaticMeshDescriptionBulkData::StaticClass();
	const struct
	{
		const UField* Type;
		const TCHAR* Name;
	} Types[] =
	{
		{ SourceModelStruct, TEXT("StaticMeshSourceModel") },
		{ BuildSettingsStruct, TEXT("MeshBuildSettings") },
		{ BulkDataClass, TEXT("StaticMeshDescriptionBulkData") },
	};
	for (const auto& Type : Types)
	{
		TestEqual(FString::Printf(TEXT("%s keeps its Engine path"), Type.Name), Type.Type->GetPathName(), FString::Printf(TEXT("/Script/Engine.%s"), Type.Name));
		TestTrue(FString::Printf(TEXT("%s is found by its Engine path"), Type.Name), FindObject<UField>(nullptr, *FString::Printf(TEXT("/Script/Engine.%s"), Type.Name)) == Type.Type);
		TestNull(FString::Printf(TEXT("%s is not in the MeshBuild package"), Type.Name), FindObject<UField>(nullptr, *FString::Printf(TEXT("/Script/MeshBuild.%s"), Type.Name)));
		TestNull(FString::Printf(TEXT("%s is not in the RenderAssets package"), Type.Name), FindObject<UField>(nullptr, *FString::Printf(TEXT("/Script/RenderAssets.%s"), Type.Name)));
	}

	const FArrayProperty* SourceModelsProperty = FindFProperty<FArrayProperty>(UStaticMesh::StaticClass(), TEXT("SourceModels"));
	UTEST_NOT_NULL(TEXT("UStaticMesh has the source models property"), SourceModelsProperty);
	const FStructProperty* SourceModelProperty = CastField<FStructProperty>(SourceModelsProperty->Inner);
	UTEST_TRUE(TEXT("The source models property holds source models"), SourceModelProperty && SourceModelProperty->Struct == SourceModelStruct);
	const FStructProperty* HiResProperty = FindFProperty<FStructProperty>(UStaticMesh::StaticClass(), TEXT("HiResSourceModel"));
	UTEST_TRUE(TEXT("The hi-res source model property holds a source model"), HiResProperty && HiResProperty->Struct == SourceModelStruct);
	const FStructProperty* BuildSettingsProperty = FindFProperty<FStructProperty>(SourceModelStruct, TEXT("BuildSettings"));
	UTEST_NOT_NULL(TEXT("The source model has the build settings property"), BuildSettingsProperty);
	UTEST_TRUE(TEXT("The source model's build settings are the RenderAssets struct"), BuildSettingsProperty->Struct == BuildSettingsStruct);
	const FObjectProperty* BulkDataProperty = FindFProperty<FObjectProperty>(SourceModelStruct, TEXT("StaticMeshDescriptionBulkData"));
	UTEST_TRUE(TEXT("The source model's bulk data is the RenderAssets class"), BulkDataProperty && BulkDataProperty->PropertyClass == BulkDataClass);
	UTEST_FALSE(TEXT("The source model's build settings are not editor-only"), BuildSettingsProperty->IsEditorOnlyProperty());

	UStaticMesh* Mesh = NewObject<UStaticMesh>(GetTransientPackage(), NAME_None, RF_Transient);
	FStaticMeshEditorData& EditorData = Mesh->GetPartial<FStaticMeshEditorData>();
	EditorData.SetNumSourceModels(1);
	UStaticMeshDescriptionBulkData* BulkData = EditorData.GetSourceModel(0).StaticMeshDescriptionBulkData;
	UTEST_NOT_NULL(TEXT("The source model has bulk data"), BulkData);
	UTEST_TRUE(TEXT("The source model's bulk data belongs to the mesh"), BulkData->GetOuter() == Mesh);
	// The mesh description the bulk data hands out is the static mesh description its constructor preallocates
	const UMeshDescriptionBase* Created = BulkData->CreateMeshDescription();
	UTEST_TRUE(TEXT("The bulk data's mesh description is a static mesh description it owns"),
		Created && Created->IsA<UStaticMeshDescription>() && Created->GetOuter() == BulkData);
	EditorData.GetSourceModel(0).ClearMeshDescription();

	TArray<FName> LODGroups;
	FStaticMeshEditorData::GetLODGroups(LODGroups);
	const FName* LODGroup = LODGroups.FindByPredicate([](FName Name) { return Name != NAME_None; });
	if (!LODGroup)
	{
		// A project may define only the default group, which SetLODGroup leaves the light map resolution alone for
		AddInfo(TEXT("The running platform has no LOD group besides None, so SetLODGroup's light map resolution is not checked."));
		return true;
	}
	const ITargetPlatform* RunningPlatform = GetTargetPlatformManagerRef().GetRunningTargetPlatform();
	UTEST_NOT_NULL(TEXT("There is a running platform"), RunningPlatform);
	const FStaticMeshLODGroup& GroupSettings = RunningPlatform->GetStaticMeshLODSettings().GetLODGroup(*LODGroup);
	IStaticMeshExtension* Extension = Cast<IStaticMeshExtension>(Mesh);
	UTEST_NOT_NULL(TEXT("The mesh has its extension"), Extension);
	Extension->SetLightMapResolution(GroupSettings.GetDefaultLightMapResolution() + 4);
	EditorData.SetLODGroup(*LODGroup, /*bRebuildImmediately*/ false, /*bAllowModify*/ false);
	UTEST_EQUAL(TEXT("SetLODGroup sets the LOD group"), Mesh->GetLODGroup(), *LODGroup);
	UTEST_EQUAL(TEXT("SetLODGroup gives the mesh the group's light map resolution"), Extension->GetLightMapResolution(), GroupSettings.GetDefaultLightMapResolution());
	UTEST_EQUAL(TEXT("The Engine data reads the same light map resolution"), Mesh->GetPartial<FStaticMeshEngineData>().GetLightMapResolution(), GroupSettings.GetDefaultLightMapResolution());

	return true;
}

#endif // WITH_EDITOR

#endif // WITH_DEV_AUTOMATION_TESTS && WITH_EDITORONLY_DATA
