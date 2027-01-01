// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Animation/AnimSequence.h"
#include "Animation/Skeleton.h"
#include "Editor.h"
#include "Engine/SkeletalMesh.h"
#include "Engine/SkeletalMeshLODSettings.h"
#include "Engine/SkinnedAssetCommon.h"
#include "HAL/FileManager.h"
#include "ImportUtils/SkeletalMeshImportUtils.h"
#include "ImportUtils/SkelImport.h"
#include "MeshDescription.h"
#include "Misc/AutomationTest.h"
#include "Misc/FileHelper.h"
#include "Misc/Guid.h"
#include "Misc/PackageName.h"
#include "Misc/Paths.h"
#include "Misc/ScopeExit.h"
#include "ReferenceSkeleton.h"
#include "Rendering/SkeletalMeshLODModel.h"
#include "Rendering/SkeletalMeshModel.h"
#include "ScopedTransaction.h"
#include "SkeletalMeshEngineData.h"
#include "SkinnedAssetCompiler.h"
#include "UObject/FortniteMainBranchObjectVersion.h"
#include "UObject/Linker.h"
#include "UObject/Package.h"
#include "UObject/SavePackage.h"
#include "UObject/UObjectGlobals.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

namespace UE::Private::SkeletalMeshSourceDataTest
{

constexpr EAutomationTestFlags TestFlags = EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter;

// Two copies of a mesh with 3 LODs, a bake pose and an override on LODs 0 and 2, and none on LOD 1.
const TCHAR* const MeshPath = TEXT("/EditorTests/SkeletalMesh/SKM_BakePoses.SKM_BakePoses");
// This one has its LOD settings in the LODInfo array that assets had before source models, and only defaults in its source models. Saving it
// again in the editor converts it, and then it doesn't test anything.
const TCHAR* const OldMeshPath = TEXT("/EditorTests/SkeletalMesh/SKM_BakePosesInLODInfo.SKM_BakePosesInLODInfo");

const TCHAR* const PosePath = TEXT("/Engine/Tutorial/SubEditors/TutorialAssets/Character/Tutorial_Idle.Tutorial_Idle");
const TCHAR* const PoseOverridePath = TEXT("/Engine/Tutorial/SubEditors/TutorialAssets/Character/Tutorial_Walk_Fwd.Tutorial_Walk_Fwd");

// What GetPoses gives for the meshes above
const TCHAR* const ExpectedPoses = TEXT("Tutorial_Idle+Tutorial_Walk_Fwd, None+None, Tutorial_Idle+Tutorial_Walk_Fwd");
// What GetSettings gives for them
const TCHAR* const ExpectedSettings = TEXT("0.75 0.25 2.00 LOD0.fbx, 0.50 0.50 3.00 LOD1.fbx, 0.25 0.75 4.00 LOD2.fbx");

// The next four functions are the only ones here that know where a mesh keeps its bake poses.

void SetPoses(USkeletalMesh* Mesh, int32 LODIndex, UAnimSequence* Pose, UAnimSequence* PoseOverride)
{
	FSkeletalMeshLODInfo& LODInfo = *Mesh->GetLODInfo(LODIndex);
	LODInfo.BakePose = Pose;
	LODInfo.BakePoseOverride = PoseOverride;
}

// The bake pose and the override of each LOD, as text, so that a failed test shows them.
FString GetPoses(const USkeletalMesh* Mesh)
{
	TArray<FString> LODs;
	for (int32 LODIndex = 0; LODIndex < Mesh->GetLODNum(); ++LODIndex)
	{
		const FSkeletalMeshLODInfo& LODInfo = *Mesh->GetLODInfo(LODIndex);
		LODs.Add(GetNameSafe(LODInfo.BakePose) + TEXT("+") + GetNameSafe(LODInfo.BakePoseOverride));
	}
	return FString::Join(LODs, TEXT(", "));
}

// The build key of a LOD with default settings and these poses
FGuid ComputeDefaultKey(UAnimSequence* Pose, UAnimSequence* PoseOverride)
{
	FSkeletalMeshLODInfo LODInfo;
	LODInfo.BakePose = Pose;
	LODInfo.BakePoseOverride = PoseOverride;
	return LODInfo.ComputeDeriveDataCacheKey(nullptr);
}

// The build key of a LOD of a mesh
FGuid ComputeKey(USkeletalMesh* Mesh, int32 LODIndex)
{
	return Mesh->GetLODInfo(LODIndex)->ComputeDeriveDataCacheKey(nullptr, Mesh->ShouldUseDirectConversion());
}

// The LOD settings that the test meshes set to other values than the defaults, as text.
FString GetSettings(const USkeletalMesh* Mesh)
{
	TArray<FString> LODs;
	for (int32 LODIndex = 0; LODIndex < Mesh->GetLODNum(); ++LODIndex)
	{
		const FSkeletalMeshLODInfo& LODInfo = *Mesh->GetLODInfo(LODIndex);
		LODs.Add(FString::Printf(TEXT("%.2f %.2f %.2f %s"), LODInfo.ScreenSize.Default, LODInfo.LODHysteresis, LODInfo.WeightOfPrioritization, *LODInfo.SourceImportFilename));
	}
	return FString::Join(LODs, TEXT(", "));
}

void FinishCompilation(USkeletalMesh* Mesh)
{
	USkinnedAsset* SkinnedAssets[] = { Mesh };
	FSkinnedAssetCompilingManager::Get().FinishCompilation(SkinnedAssets);
}

USkeletalMesh* LoadMesh(FAutomationTestBase& Test, const TCHAR* Path)
{
	USkeletalMesh* Mesh = LoadObject<USkeletalMesh>(nullptr, Path);
	if (!Mesh)
	{
		Test.AddError(FString::Printf(TEXT("%s doesn't load"), Path));
		return nullptr;
	}
	FinishCompilation(Mesh);
	return Mesh;
}

USkeletalMesh* DuplicateMesh(USkeletalMesh* SourceMesh)
{
	USkeletalMesh* Mesh = DuplicateObject<USkeletalMesh>(SourceMesh, GetTransientPackage());
	// The copy must not keep the asset's standalone flag, or it would outlive the test.
	Mesh->ClearFlags(RF_Standalone | RF_Public);
	Mesh->SetFlags(RF_Transient);
	FinishCompilation(Mesh);
	return Mesh;
}

// A copy of the mesh with bake poses. Null, with an error, when its asset doesn't load.
USkeletalMesh* CreateMesh(FAutomationTestBase& Test)
{
	USkeletalMesh* SourceMesh = LoadMesh(Test, MeshPath);
	return SourceMesh ? DuplicateMesh(SourceMesh) : nullptr;
}

bool LoadPoses(FAutomationTestBase& Test, UAnimSequence*& OutPose, UAnimSequence*& OutPoseOverride)
{
	OutPose = LoadObject<UAnimSequence>(nullptr, PosePath);
	OutPoseOverride = LoadObject<UAnimSequence>(nullptr, PoseOverridePath);
	return Test.TestNotNull(TEXT("The bake pose loads"), OutPose) && Test.TestNotNull(TEXT("The bake pose override loads"), OutPoseOverride);
}

} // namespace UE::Private::SkeletalMeshSourceDataTest

// Catches: a change to what the bake poses add to the build key, which builds every mesh with a pose again. The recorded keys may only change
// together with a deliberate change to the key.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSkeletalMeshBakePoseKeyTest, "Editor.Meshes.SkeletalMesh.SourceData.BakePoseKey", UE::Private::SkeletalMeshSourceDataTest::TestFlags)
bool FSkeletalMeshBakePoseKeyTest::RunTest(const FString& Parameters)
{
	using namespace UE::Private::SkeletalMeshSourceDataTest;

	UAnimSequence* Pose = nullptr;
	UAnimSequence* PoseOverride = nullptr;
	if (!LoadPoses(*this, Pose, PoseOverride))
	{
		return false;
	}
	TestEqual(TEXT("The key without a pose"), ComputeDefaultKey(nullptr, nullptr).ToString(), TEXT("2784DBEEB34FBC4872EE5E88586C701A"));
	TestEqual(TEXT("The key with a pose"), ComputeDefaultKey(Pose, nullptr).ToString(), TEXT("C36C582FE555C7C5C763DA4111691082"));
	TestEqual(TEXT("The key with an override"), ComputeDefaultKey(nullptr, PoseOverride).ToString(), TEXT("FB2812F2F40B8FE4CAA893DBB2B61520"));
	TestEqual(TEXT("The key with both"), ComputeDefaultKey(Pose, PoseOverride).ToString(), TEXT("5832CD6E831C276AB7218CFA187D1565"));
	return true;
}

// Catches: a mesh whose key doesn't have the poses of its LODs, which then isn't built again when a pose changes, and LODs whose stored key
// differs from the one that the editor compares it with.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSkeletalMeshBakePoseMeshKeyTest, "Editor.Meshes.SkeletalMesh.SourceData.BakePoseMeshKey", UE::Private::SkeletalMeshSourceDataTest::TestFlags)
bool FSkeletalMeshBakePoseMeshKeyTest::RunTest(const FString& Parameters)
{
	using namespace UE::Private::SkeletalMeshSourceDataTest;

	UAnimSequence* Pose = nullptr;
	UAnimSequence* PoseOverride = nullptr;
	USkeletalMesh* Mesh = CreateMesh(*this);
	if (!Mesh || !LoadPoses(*this, Pose, PoseOverride))
	{
		return false;
	}
	ON_SCOPE_EXIT { Mesh->MarkAsGarbage(); };

	// A build stores the key of each LOD.
	Mesh->Build();
	FinishCompilation(Mesh);
	for (int32 LODIndex = 0; LODIndex < Mesh->GetLODNum(); ++LODIndex)
	{
		const FGuid StoredKey = Mesh->GetLODInfo(LODIndex)->BuildGUID;
		TestEqual(FString::Printf(TEXT("The stored key of LOD %d"), LODIndex), StoredKey.ToString(), ComputeKey(Mesh, LODIndex).ToString());
	}
	const FString Key = Mesh->GetDerivedDataKey();

	SetPoses(Mesh, 1, Pose, nullptr);
	const FString KeyWithPose = Mesh->GetDerivedDataKey();
	SetPoses(Mesh, 1, nullptr, PoseOverride);
	const FString KeyWithOverride = Mesh->GetDerivedDataKey();
	SetPoses(Mesh, 1, nullptr, nullptr);
	TestNotEqual(TEXT("A pose changes the key"), KeyWithPose, Key);
	TestNotEqual(TEXT("An override changes the key"), KeyWithOverride, Key);
	TestNotEqual(TEXT("A pose and an override give other keys"), KeyWithPose, KeyWithOverride);
	TestEqual(TEXT("Without them the key is the old one"), Mesh->GetDerivedDataKey(), Key);
	return true;
}

// Catches: a reduction that uses the shared pose instead of the mesh's override, or a pose of another skeleton.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSkeletalMeshGetBakePoseTest, "Editor.Meshes.SkeletalMesh.SourceData.GetBakePose", UE::Private::SkeletalMeshSourceDataTest::TestFlags)
bool FSkeletalMeshGetBakePoseTest::RunTest(const FString& Parameters)
{
	using namespace UE::Private::SkeletalMeshSourceDataTest;

	UAnimSequence* Pose = nullptr;
	UAnimSequence* PoseOverride = nullptr;
	USkeletalMesh* Mesh = CreateMesh(*this);
	if (!Mesh || !LoadPoses(*this, Pose, PoseOverride))
	{
		return false;
	}
	ON_SCOPE_EXIT { Mesh->MarkAsGarbage(); };

	TestTrue(TEXT("The override is used first"), Mesh->GetBakePose(0) == PoseOverride);
	TestNull(TEXT("A LOD without poses"), Mesh->GetBakePose(1));
	TestNull(TEXT("A LOD that doesn't exist"), Mesh->GetBakePose(3));
	SetPoses(Mesh, 0, Pose, nullptr);
	TestTrue(TEXT("The pose is used without an override"), Mesh->GetBakePose(0) == Pose);
	Mesh->GetPartial<FSkeletalMeshEngineData>().SetSkeleton(NewObject<USkeleton>(GetTransientPackage()));
	TestNull(TEXT("A pose of another skeleton isn't used"), Mesh->GetBakePose(0));
	return true;
}

// Catches: bake poses and other LOD settings of saved meshes that are lost, or on another LOD, after loading them, or after saving and loading
// them again. Also a key that differs after loading, which builds the mesh again in each session.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSkeletalMeshBakePoseSaveLoadTest, "Editor.Meshes.SkeletalMesh.SourceData.SaveAndLoad", UE::Private::SkeletalMeshSourceDataTest::TestFlags)
bool FSkeletalMeshBakePoseSaveLoadTest::RunTest(const FString& Parameters)
{
	using namespace UE::Private::SkeletalMeshSourceDataTest;

	// Only the old array brings its name into the file.
	const auto HasOldArray = [this](const TCHAR* ObjectPath)
	{
		TArray<uint8> File;
		const FString Filename = FPackageName::LongPackageNameToFilename(FPackageName::ObjectPathToPackageName(FString(ObjectPath)), FPackageName::GetAssetPackageExtension());
		TestTrue(FString::Printf(TEXT("%s can be read"), *Filename), FFileHelper::LoadFileToArray(File, *Filename));
		constexpr ANSICHAR OldName[] = "LODInfo";
		for (int32 Offset = 0; Offset + static_cast<int32>(sizeof(OldName)) <= File.Num(); ++Offset)
		{
			if (FMemory::Memcmp(&File[Offset], OldName, sizeof(OldName)) == 0)
			{
				return true;
			}
		}
		return false;
	};
	TestFalse(TEXT("An asset with source models doesn't have the LODInfo array"), HasOldArray(MeshPath));
	TestTrue(TEXT("The old asset still has the LODInfo array. If it was saved again, take the previous revision back"), HasOldArray(OldMeshPath));

	for (const TCHAR* SourcePath : { MeshPath, OldMeshPath })
	{
		USkeletalMesh* SourceMesh = LoadMesh(*this, SourcePath);
		if (!SourceMesh)
		{
			return false;
		}
		TestEqual(FString::Printf(TEXT("The poses of %s"), SourcePath), GetPoses(SourceMesh), ExpectedPoses);
		TestEqual(FString::Printf(TEXT("The settings of %s"), SourcePath), GetSettings(SourceMesh), ExpectedSettings);

		// The editor doesn't validate the assets that are saved under /Temp/.
		const FString ObjectName = SourceMesh->GetName();
		const FString PackagePath = FString::Printf(TEXT("/Temp/SkeletalMeshSourceDataTest_%s/%s"), *FGuid::NewGuid().ToString(), *ObjectName);
		const FString ObjectPath = PackagePath + TEXT(".") + ObjectName;
		const FString Filename = FPackageName::LongPackageNameToFilename(PackagePath, FPackageName::GetAssetPackageExtension());
		ON_SCOPE_EXIT
		{
			// The loaded package keeps its file open.
			if (UPackage* Package = FindObject<UPackage>(nullptr, *PackagePath))
			{
				ResetLoaders(Package);
			}
			IFileManager::Get().DeleteDirectory(*FPaths::GetPath(Filename), /*RequireExists*/ false, /*Tree*/ true);
		};

		USkeletalMesh* FirstMesh = Cast<USkeletalMesh>(StaticDuplicateObject(SourceMesh, CreatePackage(*PackagePath), *ObjectName));
		FirstMesh->SetFlags(RF_Public | RF_Standalone);
		FinishCompilation(FirstMesh);

		// The first round saves a new mesh, the second one saves the mesh that was loaded.
		FString Key;
		for (int32 RoundIndex = 0; RoundIndex < 2; ++RoundIndex)
		{
			const FString Round = FString::Printf(TEXT("%s, round %d"), *ObjectName, RoundIndex);
			{
				USkeletalMesh* Mesh = FindObject<USkeletalMesh>(nullptr, *ObjectPath);
				Key = Mesh->GetDerivedDataKey();
				Mesh->GetPackage()->MarkAsFullyLoaded();
				const bool bSaved = UPackage::SavePackage(Mesh->GetPackage(), Mesh, *Filename, FSavePackageArgs());
				Mesh->ClearFlags(RF_Standalone);
				if (!TestTrue(Round + TEXT(": the mesh saves"), bSaved))
				{
					return false;
				}
			}

			CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
			if (!TestNull(Round + TEXT(": the saved mesh is gone before it is loaded"), FindObject<UPackage>(nullptr, *PackagePath)))
			{
				return false;
			}

			USkeletalMesh* LoadedMesh = LoadMesh(*this, *ObjectPath);
			if (!LoadedMesh)
			{
				return false;
			}
			TestEqual(Round + TEXT(": the poses"), GetPoses(LoadedMesh), ExpectedPoses);
			TestEqual(Round + TEXT(": the settings"), GetSettings(LoadedMesh), ExpectedSettings);
			TestEqual(Round + TEXT(": the key"), LoadedMesh->GetDerivedDataKey(), Key);
			if (RoundIndex == 1)
			{
				LoadedMesh->ClearFlags(RF_Standalone);
			}
		}
		// The next mesh is loaded from its asset, and not kept alive by this one.
		CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
	}
	return true;
}

// Catches: a duplicated mesh without the poses or the source meshes of the original, or one that is built again because its key differs.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSkeletalMeshSourceDataDuplicateTest, "Editor.Meshes.SkeletalMesh.SourceData.Duplicate", UE::Private::SkeletalMeshSourceDataTest::TestFlags)
bool FSkeletalMeshSourceDataDuplicateTest::RunTest(const FString& Parameters)
{
	using namespace UE::Private::SkeletalMeshSourceDataTest;

	USkeletalMesh* Mesh = LoadMesh(*this, MeshPath);
	USkeletalMesh* Duplicate = Mesh ? DuplicateMesh(Mesh) : nullptr;
	if (!Duplicate)
	{
		return false;
	}
	ON_SCOPE_EXIT { Duplicate->MarkAsGarbage(); };

	TestEqual(TEXT("The poses"), GetPoses(Duplicate), ExpectedPoses);
	TestEqual(TEXT("The settings"), GetSettings(Duplicate), ExpectedSettings);
	TestEqual(TEXT("The key"), Duplicate->GetDerivedDataKey(), Mesh->GetDerivedDataKey());
	const FMeshDescription* MeshDescription = Mesh->GetMeshDescription(0);
	const FMeshDescription* DuplicateDescription = Duplicate->GetMeshDescription(0);
	if (TestNotNull(TEXT("The source mesh of LOD 0"), MeshDescription) && TestNotNull(TEXT("The duplicated source mesh of LOD 0"), DuplicateDescription))
	{
		TestTrue(TEXT("LOD 0 has triangles"), MeshDescription->Triangles().Num() > 0);
		TestEqual(TEXT("The triangles of LOD 0"), DuplicateDescription->Triangles().Num(), MeshDescription->Triangles().Num());
	}
	return true;
}

// Catches: bake poses that stay at their old index when a LOD before them is removed, that aren't added or removed with the LODs, or that an
// undo doesn't bring back.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSkeletalMeshBakePoseLODsTest, "Editor.Meshes.SkeletalMesh.SourceData.AddAndRemoveLODs", UE::Private::SkeletalMeshSourceDataTest::TestFlags)
bool FSkeletalMeshBakePoseLODsTest::RunTest(const FString& Parameters)
{
	using namespace UE::Private::SkeletalMeshSourceDataTest;

	USkeletalMesh* Mesh = CreateMesh(*this);
	if (!Mesh)
	{
		return false;
	}
	ON_SCOPE_EXIT
	{
		GEditor->ResetTransaction(NSLOCTEXT("SkeletalMeshSourceDataTest", "Reset", "Skeletal Mesh Source Data Test"));
		Mesh->MarkAsGarbage();
	};
	Mesh->SetFlags(RF_Transactional);

	struct FEdit
	{
		const TCHAR* Name;
		TFunction<void()> Apply;
		const TCHAR* ExpectedPoses;
	};
	const FEdit Edits[] =
	{
		{ TEXT("Remove LOD 1"), [Mesh]() { Mesh->RemoveSourceModel(1); }, TEXT("Tutorial_Idle+Tutorial_Walk_Fwd, Tutorial_Idle+Tutorial_Walk_Fwd") },
		{ TEXT("Remove LOD 0"), [Mesh]() { Mesh->RemoveSourceModel(0); }, TEXT("None+None, Tutorial_Idle+Tutorial_Walk_Fwd") },
		{ TEXT("Add a LOD"), [Mesh]() { Mesh->AddSourceModel(); }, TEXT("Tutorial_Idle+Tutorial_Walk_Fwd, None+None, Tutorial_Idle+Tutorial_Walk_Fwd, None+None") },
		{ TEXT("Add a generated LOD"), [Mesh]() { Mesh->AddSourceModel(/*bAutoGenerated*/ true); },
			TEXT("Tutorial_Idle+Tutorial_Walk_Fwd, None+None, Tutorial_Idle+Tutorial_Walk_Fwd, Tutorial_Idle+Tutorial_Walk_Fwd") },
		{ TEXT("Set more LODs"), [Mesh]() { Mesh->SetNumSourceModels(4); }, TEXT("Tutorial_Idle+Tutorial_Walk_Fwd, None+None, Tutorial_Idle+Tutorial_Walk_Fwd, None+None") },
		{ TEXT("Set fewer LODs"), [Mesh]() { Mesh->SetNumSourceModels(1); }, TEXT("Tutorial_Idle+Tutorial_Walk_Fwd") },
		{ TEXT("Set fewer, then more"), [Mesh]() { Mesh->SetNumSourceModels(2); Mesh->SetNumSourceModels(3); }, TEXT("Tutorial_Idle+Tutorial_Walk_Fwd, None+None, None+None") },
	};
	for (const FEdit& Edit : Edits)
	{
		{
			FScopedTransaction Transaction(FText::FromString(Edit.Name));
			Mesh->Modify();
			Edit.Apply();
		}
		TestEqual(FString::Printf(TEXT("%s: the poses"), Edit.Name), GetPoses(Mesh), Edit.ExpectedPoses);

		TestTrue(FString::Printf(TEXT("%s: undo"), Edit.Name), GEditor->UndoTransaction());
		FinishCompilation(Mesh);
		TestEqual(FString::Printf(TEXT("%s: the poses after undo"), Edit.Name), GetPoses(Mesh), ExpectedPoses);
		TestEqual(FString::Printf(TEXT("%s: the settings after undo"), Edit.Name), GetSettings(Mesh), ExpectedSettings);
	}
	return true;
}

// Catches: counts from before the reduction that stay at their old index when a LOD is removed. The reduction then takes a LOD for reduced
// that isn't, or the other way round.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSkeletalMeshReductionCountsTest, "Editor.Meshes.SkeletalMesh.SourceData.ReductionCounts", UE::Private::SkeletalMeshSourceDataTest::TestFlags)
bool FSkeletalMeshReductionCountsTest::RunTest(const FString& Parameters)
{
	using namespace UE::Private::SkeletalMeshSourceDataTest;

	USkeletalMesh* Mesh = CreateMesh(*this);
	if (!Mesh)
	{
		return false;
	}
	ON_SCOPE_EXIT { Mesh->MarkAsGarbage(); };

	TArray<FInlineReductionCacheData>& Counts = Mesh->GetImportedModel()->InlineReductionCacheDatas;
	if (!TestEqual(TEXT("A built mesh has counts for each LOD"), Counts.Num(), Mesh->GetLODNum()))
	{
		return false;
	}
	for (int32 LODIndex = 0; LODIndex < Counts.Num(); ++LODIndex)
	{
		Counts[LODIndex].SetCacheGeometryInfo(300 + LODIndex, 100 + LODIndex);
	}
	Mesh->RemoveSourceModel(1);
	if (!TestEqual(TEXT("The counts are removed with the LOD"), Counts.Num(), 2))
	{
		return false;
	}
	uint32 NumVertices = 0;
	uint32 NumTriangles = 0;
	Counts[1].GetCacheGeometryInfo(NumVertices, NumTriangles);
	TestEqual(TEXT("The vertices of the last LOD move down with it"), NumVertices, 302u);
	TestEqual(TEXT("The triangles of the last LOD move down with it"), NumTriangles, 102u);
	return true;
}

// Catches: bake poses that a reimport of the base LOD loses, on the LOD itself or on the LODs that it keeps from the old mesh.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSkeletalMeshBakePoseReimportTest, "Editor.Meshes.SkeletalMesh.SourceData.Reimport", UE::Private::SkeletalMeshSourceDataTest::TestFlags)
bool FSkeletalMeshBakePoseReimportTest::RunTest(const FString& Parameters)
{
	using namespace UE::Private::SkeletalMeshSourceDataTest;

	AddExpectedMessagePlain(TEXT("Root Bone is 'OtherRoot' instead of 'Root'"), ELogVerbosity::Warning);

	// The LODs are kept in one way when the new mesh has the same bones, and in another way when it has a different root bone.
	for (const bool bSameBones : { true, false })
	{
		const FString Case = bSameBones ? TEXT("With the same bones") : TEXT("With other bones");
		USkeletalMesh* OldMesh = CreateMesh(*this);
		USkeletalMesh* NewMesh = CreateMesh(*this);
		if (!OldMesh || !NewMesh)
		{
			return false;
		}
		ON_SCOPE_EXIT
		{
			OldMesh->MarkAsGarbage();
			NewMesh->MarkAsGarbage();
		};

		// An import gives a mesh with one LOD, with default settings.
		NewMesh->SetNumSourceModels(1);
		NewMesh->GetImportedModel()->LODModels.RemoveAt(1, NewMesh->GetImportedModel()->LODModels.Num() - 1);
		*NewMesh->GetLODInfo(0) = FSkeletalMeshLODInfo();
		SetPoses(NewMesh, 0, nullptr, nullptr);
		if (!bSameBones)
		{
			FReferenceSkeleton RefSkeleton;
			{
				FReferenceSkeletonModifier Modifier(RefSkeleton, nullptr);
				Modifier.Add(FMeshBoneInfo(TEXT("OtherRoot"), TEXT("OtherRoot"), INDEX_NONE), FTransform::Identity);
			}
			NewMesh->SetRefSkeleton(RefSkeleton);
		}

		const TSharedPtr<FExistingSkelMeshData> Saved = SkeletalMeshImportUtils::SaveExistingSkelMeshData(OldMesh, /*bSaveMaterials*/ false, /*ReimportLODIndex*/ 0);
		if (!TestTrue(Case + TEXT(": the old mesh is saved"), Saved.IsValid()))
		{
			return false;
		}
		SkeletalMeshImportUtils::RestoreExistingSkelMeshData(Saved, NewMesh, /*ReimportLODIndex*/ 0, /*bCanShowDialog*/ false, /*bImportSkinningOnly*/ false, /*bForceMaterialReset*/ false);
		TestEqual(Case + TEXT(": the poses"), GetPoses(NewMesh), ExpectedPoses);
		TestEqual(Case + TEXT(": the settings"), GetSettings(NewMesh), ExpectedSettings);
	}
	return true;
}

// Catches: shared LOD settings that don't take the poses of a mesh, don't give them to one, or clear its override.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSkeletalMeshBakePoseLODSettingsTest, "Editor.Meshes.SkeletalMesh.SourceData.LODSettings", UE::Private::SkeletalMeshSourceDataTest::TestFlags)
bool FSkeletalMeshBakePoseLODSettingsTest::RunTest(const FString& Parameters)
{
	using namespace UE::Private::SkeletalMeshSourceDataTest;

	UAnimSequence* Pose = nullptr;
	UAnimSequence* PoseOverride = nullptr;
	USkeletalMesh* Mesh = CreateMesh(*this);
	if (!Mesh || !LoadPoses(*this, Pose, PoseOverride))
	{
		return false;
	}
	ON_SCOPE_EXIT { Mesh->MarkAsGarbage(); };

	USkeletalMeshLODSettings* Settings = NewObject<USkeletalMeshLODSettings>(GetTransientPackage());
	TestEqual(TEXT("The settings are taken from each LOD"), Settings->SetLODSettingsFromMesh(Mesh), 3);
	for (int32 LODIndex = 0; LODIndex < 3; ++LODIndex)
	{
		TestTrue(FString::Printf(TEXT("The shared pose of LOD %d"), LODIndex), Settings->GetSettingsForLODLevel(LODIndex).BakePose == (LODIndex == 1 ? nullptr : Pose));
	}

	// A mesh that is being imported has no skeleton yet, and takes the pose of the settings.
	Mesh->GetPartial<FSkeletalMeshEngineData>().SetSkeleton(nullptr);
	SetPoses(Mesh, 0, nullptr, PoseOverride);
	SetPoses(Mesh, 1, Pose, PoseOverride);
	SetPoses(Mesh, 2, nullptr, nullptr);
	TestEqual(TEXT("The settings are given to each LOD"), Settings->SetLODSettingsToMesh(Mesh), 3);
	TestEqual(TEXT("The mesh has the shared poses and its own overrides"), GetPoses(Mesh), TEXT("Tutorial_Idle+Tutorial_Walk_Fwd, None+Tutorial_Walk_Fwd, Tutorial_Idle+None"));
	return true;
}

// Catches: meshes from before mesh descriptions that lose their source mesh when they are loaded, or that convert only a part of it.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSkeletalMeshOldSourceMeshTest, "Editor.Meshes.SkeletalMesh.SourceData.OldSourceMesh", UE::Private::SkeletalMeshSourceDataTest::TestFlags)
bool FSkeletalMeshOldSourceMeshTest::RunTest(const FString& Parameters)
{
	using namespace UE::Private::SkeletalMeshSourceDataTest;

	// This asset has the raw mesh of its import.
	USkeletalMesh* SourceMesh = LoadMesh(*this, TEXT("/Engine/Tutorial/SubEditors/TutorialAssets/Character/TutorialTPP.TutorialTPP"));
	if (!SourceMesh)
	{
		return false;
	}
	TestTrue(TEXT("The asset is still from before mesh descriptions. If it was saved again, this test needs another one"),
		SourceMesh->GetLinkerCustomVersion(FFortniteMainBranchObjectVersion::GUID) < FFortniteMainBranchObjectVersion::MeshDescriptionForSkeletalMesh);
	int32 NumTriangles = 0;
	for (const FSkelMeshSection& Section : SourceMesh->GetImportedModel()->LODModels[0].Sections)
	{
		NumTriangles += Section.NumTriangles;
	}
	TestTrue(TEXT("The mesh has triangles"), NumTriangles > 0);

	const auto TestSourceMesh = [this, NumTriangles](const TCHAR* Name, const USkeletalMesh* Mesh)
	{
		TestTrue(FString::Printf(TEXT("%s has a source mesh"), Name), Mesh->HasMeshDescription(0));
		const FMeshDescription* MeshDescription = Mesh->GetMeshDescription(0);
		if (TestNotNull(FString::Printf(TEXT("%s converts its source mesh"), Name), MeshDescription))
		{
			TestEqual(FString::Printf(TEXT("%s has all triangles"), Name), MeshDescription->Triangles().Num(), NumTriangles);
		}
	};
	// The asset comes first, because duplicating it converts its source mesh.
	TestSourceMesh(TEXT("The asset"), SourceMesh);
	USkeletalMesh* Duplicate = DuplicateMesh(SourceMesh);
	ON_SCOPE_EXIT { Duplicate->MarkAsGarbage(); };
	TestSourceMesh(TEXT("The duplicate"), Duplicate);
	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR
