// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "SkeletalMeshEngineData.h"

#include "Animation/AnimInstance.h"
#include "Animation/MeshDeformer.h"
#include "Animation/MeshDeformerCollection.h"
#include "Animation/NodeMappingContainer.h"
#include "Animation/Skeleton.h"
#include "ClothingAssetBase.h"
#include "EditorFramework/AssetImportData.h"
#include "Engine/AssetUserData.h"
#include "Engine/SkeletalMeshSocket.h"
#include "Factories/FbxSkeletalMeshImportData.h"
#include "ImportUtils/SkeletalMeshImportUtils.h"
#include "ImportUtils/SkelImport.h"
#include "Misc/AutomationTest.h"
#include "Misc/ConfigCacheIni.h"
#include "Misc/ScopeExit.h"
#include "PhysicsEngine/BodySetup.h"
#include "PhysicsEngine/PhysicsAsset.h"
#include "Rendering/SkeletalMeshModel.h"
#include "Rendering/SkeletalMeshRenderData.h"
#include "Serialization/CookedPropertyOrder.h"
#include "SkinnedAssetCompiler.h"
#include "SkinnedAssetEngineFunctions.h"
#include "ThumbnailRendering/SceneThumbnailInfo.h"
#include "UObject/Package.h"
#include "UObject/UnrealType.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITORONLY_DATA

namespace UE::Private::SkeletalMeshEngineDataTest
{

// A built mesh with bones, a skeleton and a physics asset. Null, with an error, when its asset doesn't load.
USkeletalMesh* CreateBuiltMesh(FAutomationTestBase& Test)
{
	USkeletalMesh* SourceMesh = LoadObject<USkeletalMesh>(nullptr, TEXT("/Engine/Tutorial/SubEditors/TutorialAssets/Character/TutorialTPP.TutorialTPP"));
	if (!SourceMesh)
	{
		Test.AddError(TEXT("The source mesh doesn't load"));
		return nullptr;
	}
	// The copy must not keep the asset's standalone flag, or it would outlive the test.
	USkeletalMesh* Mesh = DuplicateObject<USkeletalMesh>(SourceMesh, GetTransientPackage());
	Mesh->ClearFlags(RF_Standalone | RF_Public);
	Mesh->SetFlags(RF_Transient);
	USkinnedAsset* SkinnedAssets[] = { Mesh };
	FSkinnedAssetCompilingManager::Get().FinishCompilation(SkinnedAssets);
	return Mesh;
}

USkeletalMeshSocket* CreateSocket(USkeletalMesh* Mesh, FName SocketName, FName BoneName)
{
	USkeletalMeshSocket* Socket = NewObject<USkeletalMeshSocket>(Mesh);
	Socket->SocketName = SocketName;
	Socket->BoneName = BoneName;
	return Socket;
}

// Saving a mesh for a reimport roots copies of its asset user data, which only a restore unroots.
void UnrootAssetUserData(const TSharedPtr<FExistingSkelMeshData>& Saved)
{
	if (Saved.IsValid())
	{
		for (const TPair<UAssetUserData*, bool>& UserData : Saved->ExistingAssetUserData)
		{
			if (UserData.Value)
			{
				UserData.Key->RemoveFromRoot();
			}
		}
	}
}

// Checks that Name is an object property of the asset's class that reads Expected from the asset.
void TestObjectProperty(FAutomationTestBase& Test, const USkinnedAsset* Asset, FName Name, const UObject* Expected)
{
	const FObjectPropertyBase* Property = FindFProperty<FObjectPropertyBase>(Asset->GetClass(), Name);
	if (!Property)
	{
		Test.AddError(FString::Printf(TEXT("%s is not an object property of %s"), *Name.ToString(), *Asset->GetClass()->GetName()));
		return;
	}
	Test.TestTrue(FString::Printf(TEXT("The property %s reads what its setter wrote"), *Name.ToString()), Property->GetObjectPropertyValue_InContainer(Asset) == Expected);
}

// The names of the properties in Order, from the one named First, as many as Num.
TArray<FName> GetNamesFrom(const TArray<FProperty*>& Order, FName First, int32 Num)
{
	TArray<FName> Names;
	const int32 Start = Order.IndexOfByPredicate([First](const FProperty* Property) { return Property->GetFName() == First; });
	for (int32 Index = Start; Start != INDEX_NONE && Index < Order.Num() && Names.Num() < Num; ++Index)
	{
		Names.Add(Order[Index]->GetFName());
	}
	return Names;
}

void TestOrder(FAutomationTestBase& Test, const TArray<FProperty*>& Order, std::initializer_list<const TCHAR*> Expected)
{
	TArray<FName> ExpectedNames;
	for (const TCHAR* Name : Expected)
	{
		ExpectedNames.Add(FName(Name));
	}
	const TArray<FName> Names = GetNamesFrom(Order, ExpectedNames[0], ExpectedNames.Num());
	Test.TestEqual(FString::Printf(TEXT("The order from %s"), *ExpectedNames[0].ToString()),
		FString::JoinBy(Names, TEXT(","), [](FName Name) { return Name.ToString(); }),
		FString::JoinBy(ExpectedNames, TEXT(","), [](FName Name) { return Name.ToString(); }));
}

} // namespace UE::Private::SkeletalMeshEngineDataTest

/**
 * The accessors of the Engine partial and the reflected properties of USkeletalMesh read and write the same members, and the properties
 * keep the names, flags, defaults and Blueprint accessors that assets, Blueprints and tools rely on.
 */
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSkeletalMeshEngineDataMembersTest, "Editor.Meshes.SkeletalMesh.EngineDataMembers", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FSkeletalMeshEngineDataMembersTest::RunTest(const FString& Parameters)
{
	using namespace UE::Private::SkeletalMeshEngineDataTest;

	USkeletalMesh* Mesh = NewObject<USkeletalMesh>(GetTransientPackage(), NAME_None, RF_Transient);
	FSkeletalMeshEngineData& Data = Mesh->GetPartial<FSkeletalMeshEngineData>();
	const FSkeletalMeshEngineData& ConstData = Data;

	TestEqual(TEXT("The post process LOD threshold is off by default"), Data.GetPostProcessAnimGraphLODThreshold(), (int32)INDEX_NONE);
	TestFalse(TEXT("Per poly collision is off by default"), Data.GetEnablePerPolyCollision());
	TestFalse(TEXT("Hidden bones aren't animated by default"), Data.GetAlwaysAnimateHiddenBones());

	USkeleton* Skeleton = NewObject<USkeleton>(GetTransientPackage());
	Data.SetSkeleton(Skeleton);
	TestTrue(TEXT("Both getters return the skeleton"), Data.GetSkeleton() == Skeleton && ConstData.GetSkeleton() == Skeleton);
	TestObjectProperty(*this, Mesh, FSkeletalMeshEngineData::GetSkeletonMemberName(), Skeleton);

	UPhysicsAsset* PhysicsAsset = NewObject<UPhysicsAsset>(GetTransientPackage());
	Data.SetPhysicsAsset(PhysicsAsset);
	TestTrue(TEXT("GetPhysicsAsset returns what was set"), Data.GetPhysicsAsset() == PhysicsAsset);
	TestObjectProperty(*this, Mesh, FSkeletalMeshEngineData::GetPhysicsAssetMemberName(), PhysicsAsset);

	UPhysicsAsset* ShadowPhysicsAsset = NewObject<UPhysicsAsset>(GetTransientPackage());
	Data.SetShadowPhysicsAsset(ShadowPhysicsAsset);
	TestTrue(TEXT("GetShadowPhysicsAsset returns what was set"), Data.GetShadowPhysicsAsset() == ShadowPhysicsAsset);
	TestObjectProperty(*this, Mesh, FSkeletalMeshEngineData::GetShadowPhysicsAssetMemberName(), ShadowPhysicsAsset);

	Data.CreateBodySetup();
	UBodySetup* BodySetup = Data.GetBodySetup();
	if (TestNotNull(TEXT("CreateBodySetup makes a body setup"), BodySetup) && BodySetup)
	{
		TestTrue(TEXT("The mesh is its outer, where it looks for triangles"), BodySetup->GetOuter() == Mesh);
		TestTrue(TEXT("The body setup shares its cooked data"), BodySetup->bSharedCookedData);
	}
	Data.CreateBodySetup();
	TestTrue(TEXT("CreateBodySetup keeps the body setup there is"), Data.GetBodySetup() == BodySetup);
	TestObjectProperty(*this, Mesh, FSkeletalMeshEngineData::GetBodySetupMemberName(), BodySetup);

	UAssetImportData* ImportData = NewObject<UAssetImportData>(Mesh);
	Data.SetAssetImportData(ImportData);
	TestTrue(TEXT("GetAssetImportData returns what was set"), Data.GetAssetImportData() == ImportData);
	TestObjectProperty(*this, Mesh, FSkeletalMeshEngineData::GetAssetImportDataMemberName(), ImportData);

	UThumbnailInfo* ThumbnailInfo = NewObject<USceneThumbnailInfo>(Mesh);
	Data.SetThumbnailInfo(ThumbnailInfo);
	TestTrue(TEXT("GetThumbnailInfo returns what was set"), Data.GetThumbnailInfo() == ThumbnailInfo);
	TestObjectProperty(*this, Mesh, FSkeletalMeshEngineData::GetThumbnailInfoMemberName(), ThumbnailInfo);

	Data.SetDefaultAnimatingRig(TSoftObjectPtr<UObject>(Skeleton));
	TestTrue(TEXT("GetDefaultAnimatingRig returns what was set"), Data.GetDefaultAnimatingRig().Get() == Skeleton);
	TestNotNull(TEXT("DefaultAnimatingRig is a property"), FindFProperty<FSoftObjectProperty>(USkeletalMesh::StaticClass(), FSkeletalMeshEngineData::GetDefaultAnimatingRigMemberName()));

	Data.SetPostProcessAnimBlueprint(UAnimInstance::StaticClass());
	TestTrue(TEXT("GetPostProcessAnimBlueprint returns what was set"), Data.GetPostProcessAnimBlueprint() == UAnimInstance::StaticClass());
	TestObjectProperty(*this, Mesh, FSkeletalMeshEngineData::GetPostProcessAnimBlueprintMemberName(), UAnimInstance::StaticClass());

	TestTrue(TEXT("Without a threshold every LOD evaluates the post process graph"), Data.ShouldEvaluatePostProcessAnimGraph(7));
	Data.SetPostProcessAnimGraphLODThreshold(2);
	TestEqual(TEXT("GetPostProcessAnimGraphLODThreshold returns what was set"), Data.GetPostProcessAnimGraphLODThreshold(), 2);
	TestTrue(TEXT("The threshold LOD is evaluated"), Data.ShouldEvaluatePostProcessAnimGraph(2));
	TestFalse(TEXT("The LOD after it is not"), Data.ShouldEvaluatePostProcessAnimGraph(3));

	Data.SetEnablePerPolyCollision(true);
	Data.SetAlwaysAnimateHiddenBones(true);
	TestTrue(TEXT("The per poly collision flag is set"), Data.GetEnablePerPolyCollision());
	TestTrue(TEXT("The hidden bones flag is set"), Data.GetAlwaysAnimateHiddenBones());
	const FBoolProperty* PerPolyProperty = FindFProperty<FBoolProperty>(USkeletalMesh::StaticClass(), FSkeletalMeshEngineData::GetEnablePerPolyCollisionMemberName());
	const FBoolProperty* HiddenBonesProperty = FindFProperty<FBoolProperty>(USkeletalMesh::StaticClass(), TEXT("bAlwaysAnimateHiddenBones"));
	TestTrue(TEXT("The flags are properties that read what was set"), PerPolyProperty && PerPolyProperty->GetPropertyValue_InContainer(Mesh)
		&& HiddenBonesProperty && HiddenBonesProperty->GetPropertyValue_InContainer(Mesh));

	UNodeMappingContainer* Mapping = NewObject<UNodeMappingContainer>(Mesh);
	Data.SetNodeMappingData({ Mapping });
	TestTrue(TEXT("Both getters return the node mapping"), Data.GetNodeMappingData().Num() == 1 && ConstData.GetNodeMappingData().Num() == 1
		&& ConstData.GetNodeMappingData()[0] == Mapping);
	TestTrue(TEXT("GetNodeMappingContainer finds the mapping by its source, none here"), Data.GetNodeMappingContainer(nullptr) == Mapping);
	TestNotNull(TEXT("NodeMappingData is a property"), FindFProperty<FArrayProperty>(USkeletalMesh::StaticClass(), FSkeletalMeshEngineData::GetNodeMappingDataMemberName()));

	FPreviewAssetAttachContainer PreviewAssets;
	PreviewAssets.AddAttachedObject(Skeleton, TEXT("Bone"));
	Data.SetPreviewAttachedAssetContainer(PreviewAssets);
	TestEqual(TEXT("SetPreviewAttachedAssetContainer copies the attachments"), Data.GetPreviewAttachedAssetContainer().Num(), 1);

	// The names, flags and Blueprint accessors
	struct FExpected
	{
		const TCHAR* Name;
		EPropertyFlags Set;
		EPropertyFlags NotSet;
		const TCHAR* Getter;
	};
	const FExpected ExpectedProperties[] =
	{
		{ TEXT("Skeleton"), CPF_Edit | CPF_EditConst | CPF_BlueprintVisible | CPF_AssetRegistrySearchable | CPF_NativeAccessSpecifierPublic, CPF_Transient, TEXT("GetSkeleton") },
		{ TEXT("PhysicsAsset"), CPF_Edit | CPF_BlueprintVisible | CPF_AssetRegistrySearchable | CPF_NativeAccessSpecifierPublic, CPF_Transient, TEXT("GetPhysicsAsset") },
		{ TEXT("ShadowPhysicsAsset"), CPF_Edit | CPF_BlueprintVisible | CPF_AssetRegistrySearchable | CPF_NativeAccessSpecifierPublic, CPF_Transient, TEXT("GetShadowPhysicsAsset") },
		{ TEXT("BodySetup"), CPF_Transient | CPF_NativeAccessSpecifierPublic, CPF_Edit, nullptr },
		{ TEXT("bEnablePerPolyCollision"), CPF_Edit | CPF_NativeAccessSpecifierPublic, CPF_BlueprintVisible, nullptr },
		{ TEXT("bAlwaysAnimateHiddenBones"), CPF_Edit | CPF_NativeAccessSpecifierPrivate, CPF_BlueprintVisible, nullptr },
		{ TEXT("NodeMappingData"), CPF_Edit | CPF_EditFixedSize | CPF_BlueprintVisible, CPF_Transient, TEXT("GetNodeMappingData") },
		{ TEXT("PostProcessAnimBlueprint"), CPF_Edit | CPF_BlueprintVisible | CPF_BlueprintReadOnly, CPF_Transient, nullptr },
		{ TEXT("PostProcessAnimBPLODThreshold"), CPF_Edit | CPF_NativeAccessSpecifierPrivate, CPF_BlueprintVisible, nullptr },
		{ TEXT("MeshClothingAssets"), CPF_Edit | CPF_EditConst | CPF_BlueprintVisible, CPF_Transient, TEXT("GetMeshClothingAssets") },
		{ TEXT("Sockets"), CPF_NativeAccessSpecifierPrivate, CPF_Edit | CPF_Transient, nullptr },
		{ TEXT("DefaultMeshDeformer"), CPF_Edit | CPF_BlueprintVisible | CPF_BlueprintReadOnly | CPF_NativeAccessSpecifierProtected, CPF_Transient, TEXT("GetDefaultMeshDeformer") },
		{ TEXT("TargetMeshDeformers"), CPF_Edit | CPF_BlueprintVisible | CPF_BlueprintReadOnly | CPF_NativeAccessSpecifierProtected, CPF_Transient, TEXT("GetTargetMeshDeformers") },
		{ TEXT("DefaultAnimatingRig"), CPF_Edit | CPF_BlueprintVisible | CPF_EditorOnly, CPF_Transient, TEXT("GetDefaultAnimatingRig") },
		{ TEXT("AssetImportData"), CPF_Edit | CPF_InstancedReference | CPF_EditorOnly, CPF_Transient, nullptr },
		{ TEXT("ThumbnailInfo"), CPF_Edit | CPF_EditConst | CPF_InstancedReference | CPF_EditorOnly, CPF_Transient, nullptr },
		{ TEXT("PreviewAttachedAssetContainer"), CPF_EditorOnly, CPF_Edit | CPF_Transient, nullptr },
		{ TEXT("ClothingAssets"), CPF_EditorOnly | CPF_Deprecated, CPF_Edit, nullptr },
		{ TEXT("MorphTargets"), CPF_EditorOnly | CPF_Deprecated, CPF_Edit, nullptr },
	};
	for (const FExpected& Expected : ExpectedProperties)
	{
		const FProperty* Property = FindFProperty<FProperty>(USkeletalMesh::StaticClass(), Expected.Name);
		if (!Property)
		{
			AddError(FString::Printf(TEXT("%s is not a property of USkeletalMesh"), Expected.Name));
			continue;
		}
		TestTrue(FString::Printf(TEXT("%s has its flags"), Expected.Name), Property->HasAllPropertyFlags(Expected.Set));
		TestFalse(FString::Printf(TEXT("%s has no other flags"), Expected.Name), Property->HasAnyPropertyFlags(Expected.NotSet));
		if (Expected.Getter)
		{
			TestEqual(FString::Printf(TEXT("%s has its Blueprint getter"), Expected.Name), Property->GetMetaData(TEXT("BlueprintGetter")), FString(Expected.Getter));
			TestNotNull(FString::Printf(TEXT("%s is a function of the class"), Expected.Getter), USkeletalMesh::StaticClass()->FindFunctionByName(Expected.Getter));
		}
	}
	return true;
}

/** Sockets are added to and found on the mesh first and its skeleton second, with the index that GetSocketByIndex takes. */
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSkeletalMeshEngineDataSocketsTest, "Editor.Meshes.SkeletalMesh.EngineDataSockets", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FSkeletalMeshEngineDataSocketsTest::RunTest(const FString& Parameters)
{
	using namespace UE::Private::SkeletalMeshEngineDataTest;

	USkeletalMesh* Mesh = CreateBuiltMesh(*this);
	if (!Mesh)
	{
		return false;
	}
	ON_SCOPE_EXIT { Mesh->MarkAsGarbage(); };
	const FReferenceSkeleton& RefSkeleton = Mesh->GetRefSkeleton();
	if (!TestTrue(TEXT("The mesh has bones"), RefSkeleton.GetNum() > 1))
	{
		return false;
	}

	// An own skeleton, so that the test doesn't change the asset's
	USkeleton* Skeleton = NewObject<USkeleton>(GetTransientPackage(), NAME_None, RF_Transient);
	Skeleton->MergeAllBonesToBoneTree(Mesh);
	FSkeletalMeshEngineData& Data = Mesh->GetPartial<FSkeletalMeshEngineData>();
	Data.SetSkeleton(Skeleton);
	Data.GetMeshOnlySocketList().Reset();
	TestEqual(TEXT("No sockets at first"), Data.NumSockets(), 0);

	USkeletalMeshSocket* MeshSocket = NewObject<USkeletalMeshSocket>(Mesh);
	MeshSocket->SocketName = TEXT("MeshSocket");
	MeshSocket->BoneName = RefSkeleton.GetBoneName(1);
	MeshSocket->RelativeLocation = FVector(1.0, 2.0, 3.0);
	Data.AddSocket(MeshSocket);

	USkeletalMeshSocket* SharedSocket = NewObject<USkeletalMeshSocket>(Mesh);
	SharedSocket->SocketName = TEXT("SharedSocket");
	Data.AddSocket(SharedSocket, /*bAddToSkeleton*/ true);
	TestEqual(TEXT("A socket without a bone gets the root"), SharedSocket->BoneName, RefSkeleton.GetBoneName(0));
	TestEqual(TEXT("The skeleton has a copy of the shared socket"), Skeleton->Sockets.Num(), 1);

	USkeletalMeshSocket* SkeletonSocket = NewObject<USkeletalMeshSocket>(Skeleton);
	SkeletonSocket->SocketName = TEXT("SkeletonSocket");
	SkeletonSocket->BoneName = RefSkeleton.GetBoneName(1);
	SkeletonSocket->RelativeLocation = FVector(4.0, 5.0, 6.0);
	Skeleton->Sockets.Add(SkeletonSocket);

	TestEqual(TEXT("NumSockets counts both lists"), Data.NumSockets(), 4);
	TestEqual(TEXT("The mesh has two of them"), Data.GetMeshOnlySocketList().Num(), 2);
	TestEqual(TEXT("The active list leaves out the skeleton's copy of a mesh socket"), Data.GetActiveSocketList().Num(), 3);
	TestTrue(TEXT("FindSocket finds the mesh's socket"), Data.FindSocket(TEXT("MeshSocket")) == MeshSocket);
	TestTrue(TEXT("FindSocket prefers the mesh's socket"), Data.FindSocket(TEXT("SharedSocket")) == SharedSocket);
	TestTrue(TEXT("FindSocket finds the skeleton's socket"), Data.FindSocket(TEXT("SkeletonSocket")) == SkeletonSocket);
	TestNull(TEXT("NAME_None finds nothing"), Data.FindSocket(NAME_None));

	int32 Index = 0;
	TestTrue(TEXT("FindSocketAndIndex finds the skeleton's socket"), Data.FindSocketAndIndex(TEXT("SkeletonSocket"), Index) == SkeletonSocket);
	TestEqual(TEXT("Its index is after the mesh's sockets"), Index, 3);
	TestTrue(TEXT("GetSocketByIndex takes that index"), Data.GetSocketByIndex(3) == SkeletonSocket);
	TestNull(TEXT("No socket after the last"), Data.GetSocketByIndex(4));

	FTransform Transform;
	int32 BoneIndex = INDEX_NONE;
	TestTrue(TEXT("FindSocketInfo finds the skeleton's socket"), Data.FindSocketInfo(TEXT("SkeletonSocket"), Transform, BoneIndex, Index) == SkeletonSocket);
	TestEqual(TEXT("FindSocketInfo returns its transform"), Transform.GetLocation(), FVector(4.0, 5.0, 6.0));
	TestEqual(TEXT("FindSocketInfo returns its bone"), BoneIndex, 1);
	TestEqual(TEXT("FindSocketInfo returns its index"), Index, 3);
	TestNull(TEXT("FindSocketInfo finds nothing for an unknown name"), Data.FindSocketInfo(TEXT("NoSuchSocket"), Transform, BoneIndex, Index));
	TestEqual(TEXT("and resets the index"), Index, (int32)INDEX_NONE);
	TestEqual(TEXT("and resets the bone"), BoneIndex, (int32)INDEX_NONE);

	// The sockets are copied with the mesh
	USkeletalMesh* Copy = DuplicateObject<USkeletalMesh>(Mesh, GetTransientPackage());
	ON_SCOPE_EXIT { Copy->MarkAsGarbage(); };
	USkinnedAsset* SkinnedAssets[] = { Copy };
	FSkinnedAssetCompilingManager::Get().FinishCompilation(SkinnedAssets);
	const FSkeletalMeshEngineData& CopyData = Copy->GetPartial<FSkeletalMeshEngineData>();
	USkeletalMeshSocket* CopiedSocket = CopyData.FindSocket(TEXT("MeshSocket"));
	TestTrue(TEXT("A copy of the mesh has its own copy of the socket"), CopiedSocket && CopiedSocket != MeshSocket && CopiedSocket->GetOuter() == Copy);
	TestTrue(TEXT("A copy of the mesh has the skeleton and the physics asset"), CopyData.GetSkeleton() == Skeleton && CopyData.GetPhysicsAsset() == Data.GetPhysicsAsset());
	return true;
}

/** Clothing assets are added, found by section and GUID, and removed with their section, and listeners hear about it. */
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSkeletalMeshEngineDataClothingTest, "Editor.Meshes.SkeletalMesh.EngineDataClothing", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FSkeletalMeshEngineDataClothingTest::RunTest(const FString& Parameters)
{
	using namespace UE::Private::SkeletalMeshEngineDataTest;

	UClass* ClothingClass = LoadClass<UClothingAssetBase>(nullptr, TEXT("/Script/ClothingSystemRuntimeCommon.ClothingAssetCommon"));
	const FStructProperty* GuidProperty = FindFProperty<FStructProperty>(UClothingAssetBase::StaticClass(), TEXT("AssetGuid"));
	USkeletalMesh* Mesh = CreateBuiltMesh(*this);
	if (!Mesh || !ClothingClass || !GuidProperty)
	{
		AddError(TEXT("The mesh, the clothing asset class or its AssetGuid is missing"));
		return false;
	}
	ON_SCOPE_EXIT { Mesh->MarkAsGarbage(); };
	FSkeletalMeshRenderData* RenderData = Mesh->GetResourceForRendering();
	if (!RenderData || RenderData->LODRenderData.IsEmpty() || RenderData->LODRenderData[0].RenderSections.IsEmpty())
	{
		AddError(TEXT("The mesh has no render sections"));
		return false;
	}

	int32 NumChanges = 0;
	FSkeletalMeshEngineData& Data = Mesh->GetPartial<FSkeletalMeshEngineData>();
	const FDelegateHandle Handle = Data.RegisterOnClothingChange(FSimpleMulticastDelegate::FDelegate::CreateLambda([&NumChanges]() { ++NumChanges; }));

	const FGuid Guid(1, 2, 3, 4);
	UClothingAssetBase* Asset = NewObject<UClothingAssetBase>(Mesh, ClothingClass);
	*GuidProperty->ContainerPtrToValuePtr<FGuid>(Asset) = Guid;
	Data.AddClothingAsset(Asset);
	TestEqual(TEXT("Adding an asset tells the listeners"), NumChanges, 1);
	Data.AddClothingAsset(NewObject<UClothingAssetBase>(GetTransientPackage(), ClothingClass));
	TestEqual(TEXT("An asset of another outer isn't added"), Data.GetMeshClothingAssets().Num(), 1);
	TestEqual(TEXT("and tells nobody"), NumChanges, 1);

	TestTrue(TEXT("GetClothingAsset finds it by its GUID"), Data.GetClothingAsset(Guid) == Asset);
	TestNull(TEXT("An invalid GUID finds nothing"), Data.GetClothingAsset(FGuid()));
	TestEqual(TEXT("GetClothingAssetIndex by asset"), Data.GetClothingAssetIndex(Asset), 0);
	TestEqual(TEXT("GetClothingAssetIndex by GUID"), Data.GetClothingAssetIndex(Guid), 0);
	TestEqual(TEXT("GetClothingAssetIndex of null"), Data.GetClothingAssetIndex((UClothingAssetBase*)nullptr), (int32)INDEX_NONE);

	TArray<UClothingAssetBase*> InUse;
	Data.GetClothingAssetsInUse(InUse);
	TestEqual(TEXT("No section uses it yet"), InUse.Num(), 0);
	TestNull(TEXT("The section has no clothing yet"), Data.GetSectionClothingAsset(0, 0));

	RenderData->LODRenderData[0].RenderSections[0].ClothingData.AssetGuid = Guid;
	const FSkeletalMeshEngineData& ConstData = Data;
	TestTrue(TEXT("The section's clothing is found"), Data.GetSectionClothingAsset(0, 0) == Asset && ConstData.GetSectionClothingAsset(0, 0) == Asset);
	TestNull(TEXT("A LOD that doesn't exist has none"), Data.GetSectionClothingAsset(100, 0));
	TestNull(TEXT("A section that doesn't exist has none"), Data.GetSectionClothingAsset(0, 100));
	Data.GetClothingAssetsInUse(InUse);
	TestTrue(TEXT("The asset is in use"), InUse.Num() == 1 && InUse[0] == Asset);

	Data.RemoveClothingAsset(0, 100);
	TestEqual(TEXT("Removing from a section without clothing tells nobody"), NumChanges, 1);

	// Unbinding clears the section of the imported model, which the mesh is then built from again
	FSkeletalMeshModel* Model = Mesh->GetImportedModel();
	if (!Model || Model->LODModels.IsEmpty() || Model->LODModels[0].Sections.IsEmpty())
	{
		AddError(TEXT("The mesh has no imported sections"));
		Data.UnregisterOnClothingChange(Handle);
		return false;
	}
	FSkelMeshSection& BoundSection = Model->LODModels[0].Sections[0];
	BoundSection.ClothingData.AssetGuid = Guid;
	BoundSection.ClothMappingDataLODs.SetNum(1);
	BoundSection.ClothMappingDataLODs[0].AddDefaulted();
	Data.RemoveClothingAsset(0, 0);
	TestEqual(TEXT("Removing it tells the listeners"), NumChanges, 2);
	USkinnedAsset* SkinnedAssets[] = { Mesh };
	FSkinnedAssetCompilingManager::Get().FinishCompilation(SkinnedAssets);
	Model = Mesh->GetImportedModel();
	TestTrue(TEXT("The imported section has no clothing"), Model && !Model->LODModels.IsEmpty() && !Model->LODModels[0].Sections.IsEmpty()
		&& !Model->LODModels[0].Sections[0].HasClothingData() && !Model->LODModels[0].Sections[0].ClothingData.AssetGuid.IsValid());
	TestNull(TEXT("The rebuilt section has no clothing"), Data.GetSectionClothingAsset(0, 0));
	TestEqual(TEXT("An asset no section uses is removed from the mesh"), Data.GetMeshClothingAssets().Num(), 0);

	Data.UnregisterOnClothingChange(Handle);
	Data.AddClothingAsset(NewObject<UClothingAssetBase>(Mesh, ClothingClass));
	TestEqual(TEXT("After unregistering, the listener isn't called"), NumChanges, 2);

	Data.SetMeshClothingAssets({ Asset });
	TestTrue(TEXT("SetMeshClothingAssets replaces the assets"), Data.GetMeshClothingAssets().Num() == 1 && Data.GetMeshClothingAssets()[0] == Asset);
	FSkinnedAssetCompilingManager::Get().FinishCompilation(SkinnedAssets);
	return true;
}

/** Casting the mesh to its collision data provider and its node mapping provider finds the Engine partial, with the mesh's data. */
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSkeletalMeshEngineDataInterfacesTest, "Editor.Meshes.SkeletalMesh.EngineDataInterfaces", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FSkeletalMeshEngineDataInterfacesTest::RunTest(const FString& Parameters)
{
	using namespace UE::Private::SkeletalMeshEngineDataTest;

	USkeletalMesh* Mesh = CreateBuiltMesh(*this);
	if (!Mesh)
	{
		return false;
	}
	ON_SCOPE_EXIT { Mesh->MarkAsGarbage(); };

	TestTrue(TEXT("The class implements the collision interface"), Mesh->GetClass()->ImplementsInterface(UInterface_CollisionDataProvider::StaticClass()));
	TestTrue(TEXT("The class implements the node mapping interface"), Mesh->GetClass()->ImplementsInterface(UNodeMappingProviderInterface::StaticClass()));

	UObject* Object = Mesh;
	IInterface_CollisionDataProvider* Collision = Cast<IInterface_CollisionDataProvider>(Object);
	INodeMappingProviderInterface* NodeMapping = Cast<INodeMappingProviderInterface>(Object);
	if (!Collision || !NodeMapping)
	{
		AddError(TEXT("A cast of the mesh doesn't find its interfaces"));
		return false;
	}

	FSkeletalMeshEngineData& Data = Mesh->GetPartial<FSkeletalMeshEngineData>();
	Data.SetEnablePerPolyCollision(false);
	FTriMeshCollisionData NoTriangles;
	TestFalse(TEXT("No triangles without per poly collision"), Collision->ContainsPhysicsTriMeshData(true));
	TestFalse(TEXT("GetPhysicsTriMeshData fails without per poly collision"), Collision->GetPhysicsTriMeshData(&NoTriangles, true));

	Data.SetEnablePerPolyCollision(true);
	const FSkeletalMeshRenderData* RenderData = Mesh->GetResourceForRendering();
	if (!RenderData || RenderData->LODRenderData.IsEmpty())
	{
		AddError(TEXT("The mesh has no render data"));
		return false;
	}
	const FSkeletalMeshLODRenderData& LOD = RenderData->LODRenderData[0];
	int32 NumTriangles = 0;
	for (const FSkelMeshRenderSection& Section : LOD.RenderSections)
	{
		NumTriangles += Section.NumTriangles;
	}
	TestTrue(TEXT("Triangles with per poly collision"), Collision->ContainsPhysicsTriMeshData(true));
	FTriMeshCollisionData Triangles;
	TestTrue(TEXT("GetPhysicsTriMeshData succeeds"), Collision->GetPhysicsTriMeshData(&Triangles, true));
	TestEqual(TEXT("It has the vertices of LOD 0"), Triangles.Vertices.Num(), (int32)LOD.GetNumVertices());
	TestEqual(TEXT("It has the triangles of LOD 0"), Triangles.Indices.Num(), NumTriangles);
	TestEqual(TEXT("It has a material for every triangle"), Triangles.MaterialIndices.Num(), NumTriangles);
	TestTrue(TEXT("Its normals are flipped and it can deform"), Triangles.bFlipNormals && Triangles.bDeformableMesh);
	FTriMeshCollisionDataEstimates Estimates;
	TestTrue(TEXT("GetTriMeshSizeEstimates succeeds"), Collision->GetTriMeshSizeEstimates(Estimates, true));
	TestEqual(TEXT("It estimates the vertices of LOD 0"), Estimates.VerticeCount, (int64)LOD.GetNumVertices());
	TestTrue(TEXT("WantsNegXTriMesh"), Collision->WantsNegXTriMesh());

	// The id is in the key of the cooked physics meshes, so a change of it cooks them all again
	FString MeshId;
	Collision->GetMeshId(MeshId);
	TestEqual(TEXT("The mesh id"), MeshId, FString(TEXT("659304F7CF5D4F31BCC54A9FBB0B49E0")));

	Data.SetBodySetup(nullptr);
	Data.BuildPhysicsData();
	const UBodySetup* BodySetup = Data.GetBodySetup();
	TestTrue(TEXT("BuildPhysicsData creates the body setup and its triangle mesh"), BodySetup && BodySetup->bCreatedPhysicsMeshes && BodySetup->TriMeshGeometries.Num() == 1);

	const FReferenceSkeleton& RefSkeleton = Mesh->GetRefSkeleton();
	const TArray<FName> NodeNames = NodeMapping->GetMappableNodeNames();
	TArray<FName> DataNames;
	TArray<FNodeItem> DataItems;
	NodeMapping->GetMappableNodeData(DataNames, DataItems);
	TestEqual(TEXT("Every bone is a mappable node"), NodeNames.Num(), RefSkeleton.GetNum());
	TestTrue(TEXT("The node data has the same names"), DataNames == NodeNames);
	if (TestTrue(TEXT("There are at least two nodes with data"), DataItems.Num() == NodeNames.Num() && NodeNames.Num() > 1))
	{
		TestEqual(TEXT("A node has the name of its bone"), NodeNames[1], RefSkeleton.GetBoneName(1));
		TestEqual(TEXT("The root has no parent"), DataItems[0].ParentName, FName(NAME_None));
		TestEqual(TEXT("A node has its parent bone"), DataItems[1].ParentName, RefSkeleton.GetBoneName(RefSkeleton.GetParentIndex(1)));
	}
	return true;
}

/** Code that only knows USkinnedAsset gets the Engine objects of each asset type through FSkinnedAssetEngineFunctions. */
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSkinnedAssetEngineFunctionsTest, "Editor.Meshes.SkeletalMesh.SkinnedAssetEngineFunctions", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FSkinnedAssetEngineFunctionsTest::RunTest(const FString& Parameters)
{
	using namespace UE::Private::SkeletalMeshEngineDataTest;

	USkeleton* Skeleton = NewObject<USkeleton>(GetTransientPackage(), NAME_None, RF_Transient);
	FTransform Transform(FVector(1.0));
	int32 BoneIndex = 0;
	int32 Index = 0;

	// A type without an own partial has none of the objects
	const FSkinnedAssetEngineFunctions& Defaults = GetDefault<USkinnedAsset>()->GetPartial<FSkinnedAssetEngineFunctions>();
	TestTrue(TEXT("No objects by default"), !Defaults.GetSkeleton() && !Defaults.GetPhysicsAsset() && !Defaults.GetShadowPhysicsAsset()
		&& !Defaults.GetDefaultMeshDeformer() && !Defaults.GetTargetMeshDeformers() && !Defaults.FindSocket(TEXT("Any")) && Defaults.GetActiveSocketList().IsEmpty());
	TestNull(TEXT("No socket by default"), Defaults.FindSocketInfo(TEXT("Any"), Transform, BoneIndex, Index));
	TestTrue(TEXT("FindSocketInfo sets its results without a socket"), Transform.Equals(FTransform::Identity) && BoneIndex == INDEX_NONE && Index == INDEX_NONE);

	// A skeletal mesh
	USkeletalMesh* Mesh = NewObject<USkeletalMesh>(GetTransientPackage(), NAME_None, RF_Transient);
	USkinnedAsset* SkinnedAsset = Mesh;
	FSkinnedAssetEngineFunctions& Functions = SkinnedAsset->GetPartial<FSkinnedAssetEngineFunctions>();
	const FSkinnedAssetEngineFunctions& ConstFunctions = Functions;
	FSkeletalMeshEngineData& Data = Mesh->GetPartial<FSkeletalMeshEngineData>();
	Functions.SetSkeleton(Skeleton);
	TestTrue(TEXT("SetSkeleton sets the mesh's skeleton"), Data.GetSkeleton() == Skeleton);
	TestTrue(TEXT("GetSkeleton returns it"), Functions.GetSkeleton() == Skeleton && ConstFunctions.GetSkeleton() == Skeleton);

	UPhysicsAsset* PhysicsAsset = NewObject<UPhysicsAsset>(GetTransientPackage());
	UPhysicsAsset* ShadowPhysicsAsset = NewObject<UPhysicsAsset>(GetTransientPackage());
	Data.SetPhysicsAsset(PhysicsAsset);
	Data.SetShadowPhysicsAsset(ShadowPhysicsAsset);
	TestTrue(TEXT("The physics assets are the mesh's"), Functions.GetPhysicsAsset() == PhysicsAsset && Functions.GetShadowPhysicsAsset() == ShadowPhysicsAsset);

	USkeletalMeshSocket* Socket = NewObject<USkeletalMeshSocket>(Mesh);
	Socket->SocketName = TEXT("Socket");
	Data.GetMeshOnlySocketList().Add(Socket);
	TestTrue(TEXT("The sockets are the mesh's"), Functions.FindSocket(TEXT("Socket")) == Socket && Functions.GetActiveSocketList().Num() == 1
		&& Functions.FindSocketInfo(TEXT("Socket"), Transform, BoneIndex, Index) == Socket && Index == 0);

	UMeshDeformerCollection* Deformers = NewObject<UMeshDeformerCollection>(GetTransientPackage());
	Data.SetTargetMeshDeformers(Deformers);
	TestTrue(TEXT("The target deformers are the mesh's"), Functions.GetTargetMeshDeformers() == Deformers);
	TestNull(TEXT("The mesh has no default deformer"), Functions.GetDefaultMeshDeformer());

	// The base class of the cloth and deformable assets, in a plugin. It has no skeleton and no physics asset of its own.
	UClass* DeformableBaseClass = LoadClass<USkinnedAsset>(nullptr, TEXT("/Script/ChaosDeformableBaseEngine.ChaosDeformableAssetBase"), nullptr, LOAD_NoWarn | LOAD_Quiet);
	if (DeformableBaseClass)
	{
		FSkinnedAssetEngineFunctions& BaseFunctions = DeformableBaseClass->GetDefaultObject<USkinnedAsset>()->GetPartial<FSkinnedAssetEngineFunctions>();
		const FSkinnedAssetEngineFunctions& ConstBaseFunctions = BaseFunctions;
		TestTrue(TEXT("The base class has no skeleton or physics assets"), !BaseFunctions.GetSkeleton() && !ConstBaseFunctions.GetSkeleton()
			&& !BaseFunctions.GetPhysicsAsset() && !BaseFunctions.GetShadowPhysicsAsset());
		BaseFunctions.SetSkeleton(Skeleton);
		TestTrue(TEXT("SetSkeleton does nothing on the base class"), !BaseFunctions.GetSkeleton() && !ConstBaseFunctions.GetSkeleton());
	}
	else
	{
		AddInfo(TEXT("The deformable base plugin isn't enabled, so its partial isn't checked."));
	}

	// A cloth asset, whose class has its own partial in a plugin
	UClass* ClothClass = LoadClass<USkinnedAsset>(nullptr, TEXT("/Script/ChaosClothAssetEngine.ChaosClothAsset"), nullptr, LOAD_NoWarn | LOAD_Quiet);
	if (!ClothClass)
	{
		AddInfo(TEXT("The cloth asset plugin isn't enabled, so its partial isn't checked."));
		return true;
	}
	USkinnedAsset* ClothAsset = NewObject<USkinnedAsset>(GetTransientPackage(), ClothClass, NAME_None, RF_Transient);
	FSkinnedAssetEngineFunctions& ClothFunctions = ClothAsset->GetPartial<FSkinnedAssetEngineFunctions>();
	ClothFunctions.SetSkeleton(Skeleton);
	TestTrue(TEXT("SetSkeleton sets the cloth asset's skeleton"), ClothFunctions.GetSkeleton() == Skeleton);
	TestObjectProperty(*this, ClothAsset, TEXT("Skeleton"), Skeleton);
	UPhysicsAsset* ClothPhysicsAsset = NewObject<UPhysicsAsset>(GetTransientPackage());
	UPhysicsAsset* ClothShadowPhysicsAsset = NewObject<UPhysicsAsset>(GetTransientPackage());
	const FObjectPropertyBase* ClothPhysicsAssetProperty = FindFProperty<FObjectPropertyBase>(ClothClass, TEXT("PhysicsAsset"));
	const FObjectPropertyBase* ClothShadowPhysicsAssetProperty = FindFProperty<FObjectPropertyBase>(ClothClass, TEXT("ShadowPhysicsAsset"));
	if (!ClothPhysicsAssetProperty || !ClothShadowPhysicsAssetProperty)
	{
		AddError(TEXT("The cloth asset has no PhysicsAsset or ShadowPhysicsAsset property"));
		return false;
	}
	ClothPhysicsAssetProperty->SetObjectPropertyValue_InContainer(ClothAsset, ClothPhysicsAsset);
	ClothShadowPhysicsAssetProperty->SetObjectPropertyValue_InContainer(ClothAsset, ClothShadowPhysicsAsset);
	TestTrue(TEXT("The physics asset is the cloth asset's"), ClothFunctions.GetPhysicsAsset() == ClothPhysicsAsset);
	TestTrue(TEXT("The shadow physics asset is the cloth asset's"), ClothFunctions.GetShadowPhysicsAsset() == ClothShadowPhysicsAsset);
	TestNull(TEXT("A cloth asset has no sockets"), ClothFunctions.FindSocket(TEXT("Socket")));
	Transform = FTransform(FVector(1.0));
	BoneIndex = 0;
	Index = 0;
	TestNull(TEXT("FindSocketInfo finds none on a cloth asset"), ClothFunctions.FindSocketInfo(TEXT("Socket"), Transform, BoneIndex, Index));
	TestTrue(TEXT("FindSocketInfo sets its results for a cloth asset"), Transform.Equals(FTransform::Identity) && BoneIndex == INDEX_NONE && Index == INDEX_NONE);
	return true;
}

/**
 * The [CookedPropertyOrder] lines for USkeletalMesh, the same as in FortniteGame/Config/DefaultEngine.ini, put the properties of the Engine
 * partial between the class's own ones, where cooked packages have them. Partial properties go after the class's, so without the lines
 * they are last. A game reads unversioned properties by their position, so the order below must not change without a new cook.
 */
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSkeletalMeshCookedPropertyOrderTest, "Editor.Meshes.SkeletalMesh.CookedPropertyOrder", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FSkeletalMeshCookedPropertyOrderTest::RunTest(const FString& Parameters)
{
	using namespace UE::Private::SkeletalMeshEngineDataTest;

	const TCHAR* Section = TEXT("CookedPropertyOrder");
	TArray<FString> SavedLines;
	GConfig->GetArray(Section, TEXT("Move"), SavedLines, GEngineIni);

	const TCHAR* const Moves[][2] =
	{
		{ TEXT("Skeleton"), TEXT("ImportedBounds") },
		{ TEXT("bEnablePerPolyCollision"), TEXT("bSupportRayTracing") },
		{ TEXT("bAlwaysAnimateHiddenBones"), TEXT("bSupportRayTracing") },
		{ TEXT("BodySetup"), TEXT("bSupportRayTracing") },
		{ TEXT("PhysicsAsset"), TEXT("bSupportRayTracing") },
		{ TEXT("ShadowPhysicsAsset"), TEXT("bSupportRayTracing") },
		{ TEXT("NodeMappingData"), TEXT("bSupportRayTracing") },
		{ TEXT("PostProcessAnimBlueprint"), TEXT("SamplingInfo") },
		{ TEXT("PostProcessAnimBPLODThreshold"), TEXT("SamplingInfo") },
		{ TEXT("MeshClothingAssets"), TEXT("SamplingInfo") },
		{ TEXT("Sockets"), TEXT("SkinWeightProfiles") },
		{ TEXT("DefaultMeshDeformer"), TEXT("OverlayMaterial") },
		{ TEXT("TargetMeshDeformers"), TEXT("OverlayMaterial") },
		{ TEXT("DefaultAnimatingRig"), TEXT("SkelMirrorAxis") },
		{ TEXT("VertexColorGuid"), TEXT("BodySetup") },
		{ TEXT("AssetImportData"), TEXT("bSupportRayTracing") },
		{ TEXT("SourceFilePath"), TEXT("bSupportRayTracing") },
		{ TEXT("SourceFileTimestamp"), TEXT("bSupportRayTracing") },
		{ TEXT("ThumbnailInfo"), TEXT("bSupportRayTracing") },
		{ TEXT("bHasCustomDefaultEditorCamera"), TEXT("bSupportRayTracing") },
		{ TEXT("DefaultEditorCameraLocation"), TEXT("bSupportRayTracing") },
		{ TEXT("DefaultEditorCameraRotation"), TEXT("bSupportRayTracing") },
		{ TEXT("DefaultEditorCameraLookAt"), TEXT("bSupportRayTracing") },
		{ TEXT("DefaultEditorCameraOrthoZoom"), TEXT("bSupportRayTracing") },
		{ TEXT("PreviewAttachedAssetContainer"), TEXT("bSupportRayTracing") },
		{ TEXT("ClothingAssets"), TEXT("BoneDrawSize") },
		{ TEXT("MorphTargets"), TEXT("LODInfo") },
	};
	TArray<FString> Lines = SavedLines;
	for (const TCHAR* const (&Move)[2] : Moves)
	{
		Lines.Add(FString::Printf(TEXT("(Struct=/Script/Engine.SkeletalMesh,Property=%s,Before=%s)"), Move[0], Move[1]));
	}
	GConfig->SetArray(Section, TEXT("Move"), Lines, GEngineIni);
	UE::CookedPropertyOrder::ResetForTest();

	TArray<FProperty*> GameOrder;
	const bool bMoved = UE::CookedPropertyOrder::GetPropertyOrder(USkeletalMesh::StaticClass(), /*bSkipEditorOnly*/ true, GameOrder);
	TArray<FProperty*> EditorOrder;
	UE::CookedPropertyOrder::GetPropertyOrder(USkeletalMesh::StaticClass(), /*bSkipEditorOnly*/ false, EditorOrder);

	GConfig->SetArray(Section, TEXT("Move"), SavedLines, GEngineIni);
	UE::CookedPropertyOrder::ResetForTest();

	TestTrue(TEXT("The lines move properties of USkeletalMesh"), bMoved);
	AddInfo(FString::Printf(TEXT("Game order: %s"), *FString::JoinBy(GameOrder, TEXT(","), [](const FProperty* Property) { return Property->GetName(); })));

	TestOrder(*this, GameOrder, { TEXT("SourceModels"), TEXT("Skeleton"), TEXT("ImportedBounds") });
	TestOrder(*this, GameOrder, { TEXT("bEnablePerPolyCollision"), TEXT("bAlwaysAnimateHiddenBones"), TEXT("BodySetup"), TEXT("PhysicsAsset"),
		TEXT("ShadowPhysicsAsset"), TEXT("NodeMappingData"), TEXT("bSupportRayTracing") });
	TestOrder(*this, GameOrder, { TEXT("PostProcessAnimBlueprint"), TEXT("PostProcessAnimBPLODThreshold"), TEXT("MeshClothingAssets"),
		TEXT("SamplingInfo"), TEXT("AssetUserData"), TEXT("Sockets"), TEXT("SkinWeightProfiles"), TEXT("DefaultMeshDeformer"),
		TEXT("TargetMeshDeformers"), TEXT("OverlayMaterial") });

	// The order with editor-only properties, which unversioned saves that keep editor data use
	TestOrder(*this, EditorOrder, { TEXT("SourceModels"), TEXT("Skeleton"), TEXT("ImportedBounds"), TEXT("ExtendedBounds"), TEXT("PositiveBoundsExtension"),
		TEXT("NegativeBoundsExtension"), TEXT("Materials"), TEXT("bSupportNaniteDeformation"), TEXT("SkelMirrorTable"), TEXT("NaniteSettings"),
		TEXT("AssemblyReferenceCache"), TEXT("MinQualityLevelLOD"), TEXT("MinLod"), TEXT("DisableBelowMinLodStripping"),
		TEXT("bOverrideLODStreamingSettings"), TEXT("bSupportLODStreaming"), TEXT("MaxNumStreamedLODs"), TEXT("MaxNumOptionalLODs"), TEXT("LODSettings"),
		TEXT("DefaultAnimatingRig"), TEXT("SkelMirrorAxis"), TEXT("SkelMirrorFlipAxis"), TEXT("bUseFullPrecisionUVs"), TEXT("bUseHighPrecisionTangentBasis"),
		TEXT("bHasVertexColors"), TEXT("bEnablePerPolyCollision"), TEXT("bAlwaysAnimateHiddenBones"), TEXT("VertexColorGuid"), TEXT("BodySetup"),
		TEXT("PhysicsAsset"), TEXT("ShadowPhysicsAsset"), TEXT("NodeMappingData"), TEXT("AssetImportData"), TEXT("SourceFilePath"),
		TEXT("SourceFileTimestamp"), TEXT("ThumbnailInfo"), TEXT("bHasCustomDefaultEditorCamera"), TEXT("DefaultEditorCameraLocation"),
		TEXT("DefaultEditorCameraRotation"), TEXT("DefaultEditorCameraLookAt"), TEXT("DefaultEditorCameraOrthoZoom"), TEXT("PreviewAttachedAssetContainer"),
		TEXT("bSupportRayTracing"), TEXT("RayTracingMinLOD"), TEXT("ClothLODBiasMode"), TEXT("FloorOffset"), TEXT("ClothingAssets"), TEXT("BoneDrawSize"),
		TEXT("PostProcessAnimBlueprint"), TEXT("PostProcessAnimBPLODThreshold"), TEXT("MeshClothingAssets"), TEXT("SamplingInfo"), TEXT("AssetUserData"),
		TEXT("AssetUserDataEditorOnly"), TEXT("Sockets"), TEXT("SkinWeightProfiles"), TEXT("DefaultMeshDeformer"), TEXT("TargetMeshDeformers"),
		TEXT("OverlayMaterial"), TEXT("OverlayMaterialMaxDrawDistance"), TEXT("ForwardAxis"), TEXT("BuildVersion"), TEXT("MeshEditorDataObject"),
		TEXT("MorphTargets"), TEXT("LODInfo") });
	return true;
}

/** A reimport of the base LOD gives the new mesh the skeleton, sockets, physics assets, clothing and other Engine data of the old one. */
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSkeletalMeshReimportKeepsEngineDataTest, "Editor.Meshes.SkeletalMesh.ReimportKeepsEngineData", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FSkeletalMeshReimportKeepsEngineDataTest::RunTest(const FString& Parameters)
{
	using namespace UE::Private::SkeletalMeshEngineDataTest;

	USkeletalMesh* OldMesh = CreateBuiltMesh(*this);
	USkeletalMesh* NewMesh = CreateBuiltMesh(*this);
	// UMeshDeformer is abstract, and the test deformer's header is private to Engine.
	UClass* DeformerClass = LoadClass<UMeshDeformer>(nullptr, TEXT("/Script/Engine.MeshDeformerTestLegacyDeformer"));
	UClass* ClothingClass = LoadClass<UClothingAssetBase>(nullptr, TEXT("/Script/ClothingSystemRuntimeCommon.ClothingAssetCommon"));
	if (!OldMesh || !NewMesh || !DeformerClass || !ClothingClass)
	{
		AddError(TEXT("A mesh, the deformer class or the clothing asset class is missing"));
		return false;
	}
	ON_SCOPE_EXIT
	{
		OldMesh->MarkAsGarbage();
		NewMesh->MarkAsGarbage();
	};
	if (!TestTrue(TEXT("The mesh has bones"), OldMesh->GetRefSkeleton().GetNum() > 1))
	{
		return false;
	}

	USkeleton* Skeleton = NewObject<USkeleton>(GetTransientPackage());
	UPhysicsAsset* PhysicsAsset = NewObject<UPhysicsAsset>(GetTransientPackage());
	UPhysicsAsset* ShadowPhysicsAsset = NewObject<UPhysicsAsset>(GetTransientPackage());
	UPhysicsAsset* PreviewingPhysicsAsset = NewObject<UPhysicsAsset>(GetTransientPackage());
	PreviewingPhysicsAsset->PreviewSkeletalMesh = OldMesh;
	UAssetImportData* ImportData = NewObject<UFbxSkeletalMeshImportData>(OldMesh);
	UThumbnailInfo* ThumbnailInfo = NewObject<USceneThumbnailInfo>(OldMesh);
	UClothingAssetBase* ClothingAsset = NewObject<UClothingAssetBase>(OldMesh, ClothingClass);
	UMeshDeformer* Deformer = NewObject<UMeshDeformer>(GetTransientPackage(), DeformerClass);
	UMeshDeformerCollection* DeformerCollection = NewObject<UMeshDeformerCollection>(GetTransientPackage());
	USkeletalMeshSocket* Socket = CreateSocket(OldMesh, TEXT("Socket"), OldMesh->GetRefSkeleton().GetBoneName(1));
	USkeletalMeshSocket* SocketWithoutBone = CreateSocket(OldMesh, TEXT("SocketWithoutBone"), TEXT("NoSuchBone"));

	FSkeletalMeshEngineData& OldData = OldMesh->GetPartial<FSkeletalMeshEngineData>();
	OldData.SetSkeleton(Skeleton);
	OldData.SetPhysicsAsset(PhysicsAsset);
	OldData.SetShadowPhysicsAsset(ShadowPhysicsAsset);
	OldData.SetPostProcessAnimBlueprint(UAnimInstance::StaticClass());
	OldData.SetDefaultAnimatingRig(TSoftObjectPtr<UObject>(Skeleton));
	OldData.SetDefaultMeshDeformer(Deformer);
	OldData.SetTargetMeshDeformers(DeformerCollection);
	OldData.SetAssetImportData(ImportData);
	OldData.SetThumbnailInfo(ThumbnailInfo);
	OldData.SetMeshClothingAssets({ ClothingAsset });
	OldData.GetMeshOnlySocketList().Reset();
	OldData.GetMeshOnlySocketList().Add(Socket);
	OldData.GetMeshOnlySocketList().Add(SocketWithoutBone);

	// What an import leaves in the new mesh
	FSkeletalMeshEngineData& NewData = NewMesh->GetPartial<FSkeletalMeshEngineData>();
	NewData.SetSkeleton(nullptr);
	NewData.SetPhysicsAsset(nullptr);
	NewData.SetShadowPhysicsAsset(nullptr);
	NewData.SetPostProcessAnimBlueprint(nullptr);
	NewData.SetAssetImportData(nullptr);
	NewData.SetThumbnailInfo(nullptr);
	NewData.GetMeshOnlySocketList().Reset();
	NewData.GetMeshOnlySocketList().Add(CreateSocket(NewMesh, TEXT("ImportedSocket"), NewMesh->GetRefSkeleton().GetBoneName(0)));

	const TSharedPtr<FExistingSkelMeshData> Saved = SkeletalMeshImportUtils::SaveExistingSkelMeshData(OldMesh, /*bSaveMaterials*/ false, /*ReimportLODIndex*/ 0);
	if (!Saved.IsValid())
	{
		AddError(TEXT("Nothing was saved"));
		return false;
	}
	SkeletalMeshImportUtils::RestoreExistingSkelMeshData(Saved, NewMesh, /*ReimportLODIndex*/ 0, /*bCanShowDialog*/ false, /*bImportSkinningOnly*/ false, /*bForceMaterialReset*/ false);

	TestTrue(TEXT("The skeleton is kept"), NewData.GetSkeleton() == Skeleton);
	TestTrue(TEXT("The physics asset is kept"), NewData.GetPhysicsAsset() == PhysicsAsset);
	TestTrue(TEXT("The shadow physics asset is kept"), NewData.GetShadowPhysicsAsset() == ShadowPhysicsAsset);
	TestTrue(TEXT("The mesh's physics asset previews the new mesh"), PhysicsAsset->PreviewSkeletalMesh.Get() == NewMesh);
	TestTrue(TEXT("A physics asset that previewed the old mesh previews the new one"), PreviewingPhysicsAsset->PreviewSkeletalMesh.Get() == NewMesh);
	TestTrue(TEXT("The post process animation blueprint is kept"), NewData.GetPostProcessAnimBlueprint() == UAnimInstance::StaticClass());
	TestTrue(TEXT("The default animating rig is kept"), NewData.GetDefaultAnimatingRig().Get() == Skeleton);
	TestTrue(TEXT("The default deformer is kept"), NewData.GetDefaultMeshDeformer() == Deformer);
	TestTrue(TEXT("The target deformers are kept"), NewData.GetTargetMeshDeformers() == DeformerCollection);
	TestTrue(TEXT("The import data is kept"), NewData.GetAssetImportData() == ImportData);
	TestTrue(TEXT("The thumbnail info is kept"), NewData.GetThumbnailInfo() == ThumbnailInfo);
	TestTrue(TEXT("The clothing asset is kept"), NewData.GetMeshClothingAssets().Num() == 1 && NewData.GetMeshClothingAssets()[0] == ClothingAsset);
	TestTrue(TEXT("Only the old socket whose bone exists is on the new mesh"), NewData.GetMeshOnlySocketList().Num() == 1 && NewData.GetMeshOnlySocketList()[0] == Socket);
	return true;
}

/** The material names of the last FBX import are saved from the mesh's import data, for the mesh and for each section of a LOD. */
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSkeletalMeshReimportSavesMaterialNamesTest, "Editor.Meshes.SkeletalMesh.ReimportSavesMaterialNames", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FSkeletalMeshReimportSavesMaterialNamesTest::RunTest(const FString& Parameters)
{
	using namespace UE::Private::SkeletalMeshEngineDataTest;

	USkeletalMesh* Mesh = CreateBuiltMesh(*this);
	if (!Mesh)
	{
		return false;
	}
	ON_SCOPE_EXIT { Mesh->MarkAsGarbage(); };

	UFbxSkeletalMeshImportData* ImportData = NewObject<UFbxSkeletalMeshImportData>(Mesh);
	Mesh->GetPartial<FSkeletalMeshEngineData>().SetAssetImportData(ImportData);
	const TSharedPtr<FExistingSkelMeshData> WithoutNames = SkeletalMeshImportUtils::SaveExistingSkelMeshData(Mesh, /*bSaveMaterials*/ false, /*ReimportLODIndex*/ 0);
	UnrootAssetUserData(WithoutNames);
	TestTrue(TEXT("Import data without names isn't used to match materials"), WithoutNames.IsValid() && !WithoutNames->UseMaterialNameSlotWorkflow && WithoutNames->LastImportMaterialOriginalNameData.IsEmpty());

	ImportData->ImportMaterialOriginalNameData = { TEXT("Skin"), TEXT("Cloth") };
	ImportData->ImportMeshLodData.AddDefaulted_GetRef().SectionOriginalMaterialName = { TEXT("Cloth"), TEXT("Skin") };
	const TSharedPtr<FExistingSkelMeshData> WithNames = SkeletalMeshImportUtils::SaveExistingSkelMeshData(Mesh, /*bSaveMaterials*/ false, /*ReimportLODIndex*/ 0);
	UnrootAssetUserData(WithNames);
	if (!WithNames.IsValid())
	{
		AddError(TEXT("Nothing was saved"));
		return false;
	}
	TestTrue(TEXT("Import data with names is used to match materials"), WithNames->UseMaterialNameSlotWorkflow);
	TestTrue(TEXT("The names of the materials are saved"), WithNames->LastImportMaterialOriginalNameData == ImportData->ImportMaterialOriginalNameData);
	TestTrue(TEXT("The names of the sections are saved"), WithNames->LastImportMeshLodSectionMaterialData.Num() == 1
		&& WithNames->LastImportMeshLodSectionMaterialData[0] == ImportData->ImportMeshLodData[0].SectionOriginalMaterialName);
	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS && WITH_EDITORONLY_DATA
