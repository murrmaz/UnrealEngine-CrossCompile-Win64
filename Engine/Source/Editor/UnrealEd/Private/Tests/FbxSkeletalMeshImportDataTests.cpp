// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "CoreMinimal.h"

#if WITH_DEV_AUTOMATION_TESTS

#include "Engine/SkeletalMesh.h"
#include "Engine/SkinnedAssetCommon.h"
#include "FbxImporter.h"
#include "MeshDescription.h"
#include "Misc/AutomationTest.h"
#include "Misc/ScopeExit.h"
#include "Rendering/SkeletalMeshLODImporterData.h"
#include "Rendering/SkeletalMeshLODModel.h"
#include "Rendering/SkeletalMeshModel.h"
#include "UObject/Package.h"

namespace UE::UnrealEd::FbxSkeletalMeshImportDataTests
{

/** Calls the importer's functions that a reimport of only the geometry or only the skinning uses. Never instantiated. */
struct FImporterAccess : UnFbx::FFbxImporter
{
	static bool ReplaceGeometry(UnFbx::FFbxImporter& Importer, const USkeletalMesh* Mesh, FSkeletalMeshImportData& ImportData)
	{
		const auto Function = &FImporterAccess::ReplaceSkeletalMeshGeometryImportData;
		return (Importer.*Function)(Mesh, &ImportData, 0);
	}

	static bool ReplaceSkinning(UnFbx::FFbxImporter& Importer, const USkeletalMesh* Mesh, FSkeletalMeshImportData& ImportData)
	{
		const auto Function = &FImporterAccess::ReplaceSkeletalMeshSkinningImportData;
		return (Importer.*Function)(Mesh, &ImportData, 0);
	}
};

/** One triangle, bound to the last of its bones, that is Height high. */
static FSkeletalMeshImportData MakeTriangle(float Height, const TCHAR* Material, TConstArrayView<const TCHAR*> BoneNames)
{
	FSkeletalMeshImportData Data;
	Data.NumTexCoords = 1;
	Data.MaxMaterialIndex = 0;
	Data.Materials.AddDefaulted_GetRef().MaterialImportName = Material;
	Data.Points = { { 0.0f, 0.0f, 0.0f }, { 100.0f, 0.0f, 0.0f }, { 0.0f, 0.0f, Height } };
	Data.PointToRawMap = { 0, 1, 2 };

	SkeletalMeshImportData::FTriangle& Face = Data.Faces.AddZeroed_GetRef();
	Face.SmoothingGroups = 1;
	Face.PolygonId = INDEX_NONE;
	const FVector2f UVs[] = { { 0.0f, 0.0f }, { 1.0f, 0.0f }, { 0.0f, 1.0f } };
	for (int32 Corner = 0; Corner < 3; ++Corner)
	{
		SkeletalMeshImportData::FVertex& Wedge = Data.Wedges.AddDefaulted_GetRef();
		Wedge.VertexIndex = Corner;
		Wedge.UVs[0] = UVs[Corner];
		Face.WedgeIndex[Corner] = Corner;
		Data.Influences.Add({ 1.0f, Corner, BoneNames.Num() - 1 });
	}

	for (int32 BoneIndex = 0; BoneIndex < BoneNames.Num(); ++BoneIndex)
	{
		SkeletalMeshImportData::FBone& Bone = Data.RefBonesBinary.AddZeroed_GetRef();
		Bone.Name = BoneNames[BoneIndex];
		Bone.NumChildren = BoneIndex + 1 < BoneNames.Num() ? 1 : 0;
		Bone.ParentIndex = BoneIndex - 1;
		Bone.BonePos.Transform = FTransform3f::Identity;
	}
	return Data;
}

/** A mesh with one LOD that has the import data as its source mesh. It isn't built. */
static USkeletalMesh* MakeMesh(const FSkeletalMeshImportData& ImportData, FName SlotName)
{
	USkeletalMesh* Mesh = NewObject<USkeletalMesh>(GetTransientPackage(), NAME_None, RF_Transient);
	TArray<FSkeletalMaterial> Materials;
	Materials.AddDefaulted_GetRef().ImportedMaterialSlotName = SlotName;
	Mesh->SetMaterials(Materials);
	const FSkeletalMeshLODInfo& LODInfo = Mesh->AddLODInfo();
	Mesh->GetImportedModel()->LODModels.Add(new FSkeletalMeshLODModel());

	FMeshDescription MeshDescription;
	verify(ImportData.GetMeshDescription(nullptr, { SlotName }, &LODInfo.BuildSettings, MeshDescription));
	Mesh->CreateMeshDescription(0, MoveTemp(MeshDescription));
	Mesh->CommitMeshDescription(0);
	return Mesh;
}

/** Whether each of the three points has one influence, of the bone. */
static bool AreAllBoundTo(const FSkeletalMeshImportData& ImportData, int32 BoneIndex)
{
	TSet<int32> BoundPoints;
	for (const SkeletalMeshImportData::FRawBoneInfluence& Influence : ImportData.Influences)
	{
		if (Influence.BoneIndex != BoneIndex || Influence.Weight != 1.0f || !ImportData.Points.IsValidIndex(Influence.VertexIndex))
		{
			return false;
		}
		BoundPoints.Add(Influence.VertexIndex);
	}
	return ImportData.Influences.Num() == 3 && BoundPoints.Num() == 3;
}

} // namespace UE::UnrealEd::FbxSkeletalMeshImportDataTests

// Catches: a reimport of only the skinning that takes the file's geometry, or that loses the file's bones and weights.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FFbxReplaceSkeletalMeshGeometryTest, "Editor.Import.Fbx.SkeletalMesh.KeepGeometry", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FFbxReplaceSkeletalMeshGeometryTest::RunTest(const FString& Parameters)
{
	using namespace UE::UnrealEd::FbxSkeletalMeshImportDataTests;

	USkeletalMesh* Mesh = MakeMesh(MakeTriangle(100.0f, TEXT("Body"), { TEXT("Root") }), TEXT("Body"));
	ON_SCOPE_EXIT { Mesh->MarkAsGarbage(); };

	FSkeletalMeshImportData ImportData = MakeTriangle(110.0f, TEXT("Other"), { TEXT("NewRoot"), TEXT("NewTip") });
	ImportData.MorphTargetNames.Add(TEXT("Smile"));
	ImportData.MorphTargets.AddDefaulted();
	ImportData.MorphTargetModifiedPoints.AddDefaulted();
	TestTrue(TEXT("The geometry is replaced"), FImporterAccess::ReplaceGeometry(*UnFbx::FFbxImporter::GetInstance(), Mesh, ImportData));

	if (TestEqual(TEXT("The mesh's points"), ImportData.Points.Num(), 3))
	{
		TestEqual(TEXT("The height is the mesh's"), ImportData.Points[2].Z, 100.0f);
	}
	TestEqual(TEXT("The mesh's faces"), ImportData.Faces.Num(), 1);
	TestEqual(TEXT("The mesh's wedges"), ImportData.Wedges.Num(), 3);
	TestEqual(TEXT("The file's morph target is gone"), ImportData.MorphTargets.Num() + ImportData.MorphTargetNames.Num() + ImportData.MorphTargetModifiedPoints.Num(), 0);
	if (TestEqual(TEXT("The mesh's materials"), ImportData.Materials.Num(), 1))
	{
		TestEqual(TEXT("The material is the mesh's slot"), ImportData.Materials[0].MaterialImportName, TEXT("Body"));
	}

	if (TestEqual(TEXT("The file's bones"), ImportData.RefBonesBinary.Num(), 2))
	{
		TestEqual(TEXT("The bone is the file's"), ImportData.RefBonesBinary[1].Name, TEXT("NewTip"));
	}
	TestTrue(TEXT("The points are bound to the file's bone"), AreAllBoundTo(ImportData, 1));
	return true;
}

// Catches: a reimport of only the geometry that takes the file's bones or weights, or that loses the file's geometry.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FFbxReplaceSkeletalMeshSkinningTest, "Editor.Import.Fbx.SkeletalMesh.KeepSkinning", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FFbxReplaceSkeletalMeshSkinningTest::RunTest(const FString& Parameters)
{
	using namespace UE::UnrealEd::FbxSkeletalMeshImportDataTests;

	USkeletalMesh* Mesh = MakeMesh(MakeTriangle(100.0f, TEXT("Body"), { TEXT("Root"), TEXT("Tip") }), TEXT("Body"));
	ON_SCOPE_EXIT { Mesh->MarkAsGarbage(); };

	FSkeletalMeshImportData ImportData = MakeTriangle(110.0f, TEXT("Other"), { TEXT("NewRoot") });
	TestTrue(TEXT("The skinning is replaced"), FImporterAccess::ReplaceSkinning(*UnFbx::FFbxImporter::GetInstance(), Mesh, ImportData));

	if (TestEqual(TEXT("The mesh's bones"), ImportData.RefBonesBinary.Num(), 2))
	{
		TestEqual(TEXT("The bone is the mesh's"), ImportData.RefBonesBinary[1].Name, TEXT("Tip"));
	}
	TestTrue(TEXT("The points are bound to the mesh's bone"), AreAllBoundTo(ImportData, 1));
	if (TestEqual(TEXT("The file's points"), ImportData.Points.Num(), 3))
	{
		TestEqual(TEXT("The height is the file's"), ImportData.Points[2].Z, 110.0f);
	}
	TestEqual(TEXT("The material is the file's"), ImportData.Materials[0].MaterialImportName, TEXT("Other"));
	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
