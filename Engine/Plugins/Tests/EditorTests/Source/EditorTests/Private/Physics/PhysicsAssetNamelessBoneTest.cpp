// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Misc/AutomationTest.h"
#include "Animation/ReferenceSkeletonModifier.h"
#include "Engine/SkeletalMesh.h"
#include "PhysicsAssetUtils.h"
#include "PhysicsEngine/ConstraintInstance.h"
#include "PhysicsEngine/PhysicsAsset.h"
#include "PhysicsEngine/PhysicsConstraintTemplate.h"
#include "PhysicsEngine/SkeletalBodySetup.h"
#include "ReferenceSkeleton.h"
#include "Rendering/SkeletalMeshLODRenderData.h"
#include "Rendering/SkeletalMeshRenderData.h"
#include "UObject/Package.h"
#include "UObject/StrongObjectPtr.h"

#if WITH_DEV_AUTOMATION_TESTS

namespace UE::EditorTests::PhysicsAssetNamelessBone
{
	// Creates a transient skeletal mesh with a chain of bones, 10 units apart on Z, and one LOD with no vertices.
	// The vertex buffers allow CPU access, so FMeshUtilitiesEngine::CalcBoneVertInfos returns one empty entry for each bone.
	static USkeletalMesh* CreatePhysicsTestSkeletalMesh(TConstArrayView<FName> BoneNames)
	{
		USkeletalMesh* SkeletalMesh = NewObject<USkeletalMesh>(GetTransientPackage(), NAME_None, RF_Transient);
		{
			// The modifier rebuilds the reference skeleton in its destructor, so close its scope before the mesh is used
			FReferenceSkeletonModifier RefSkeletonModifier(SkeletalMesh->GetRefSkeleton(), nullptr);
			for (int32 BoneIndex = 0; BoneIndex < BoneNames.Num(); ++BoneIndex)
			{
				const FTransform BonePose(FVector(0.0, 0.0, BoneIndex > 0 ? 10.0 : 0.0));
				RefSkeletonModifier.Add(FMeshBoneInfo(BoneNames[BoneIndex], BoneNames[BoneIndex].ToString(), BoneIndex - 1), BonePose);
			}
		}

		FSkeletalMeshLODRenderData* LODRenderData = new FSkeletalMeshLODRenderData();
		for (int32 BoneIndex = 0; BoneIndex < BoneNames.Num(); ++BoneIndex)
		{
			LODRenderData->RequiredBones.Add(static_cast<FBoneIndexType>(BoneIndex));
		}

		constexpr bool bNeedsCPUAccess = true;
		LODRenderData->StaticVertexBuffers.PositionVertexBuffer.Init(0, bNeedsCPUAccess);
		LODRenderData->StaticVertexBuffers.StaticMeshVertexBuffer.Init(0, 1, bNeedsCPUAccess);
		LODRenderData->SkinWeightVertexBuffer.SetNeedsCPUAccess(bNeedsCPUAccess);

		SkeletalMesh->AllocateResourceForRendering();
		SkeletalMesh->GetResourceForRendering()->LODRenderData.Add(LODRenderData);
		SkeletalMesh->AddLODInfo();

		return SkeletalMesh;
	}

	// Parameters that create a body for every bone of a mesh with no vertices
	static FPhysAssetCreateParams MakeNamelessBoneCreateParams()
	{
		FPhysAssetCreateParams Params;
		// A body for each bone, so that the bone with no name gets a body when nothing skips it
		Params.bBodyForAll = true;
		// The mesh has no vertices: use the bone boxes and keep the default orientation
		Params.bAlwaysUseVertices = false;
		Params.bAutoOrientToBone = false;
		Params.GeomType = EFG_Sphyl;
		Params.bCreateConstraints = true;
		return Params;
	}
} // namespace UE::EditorTests::PhysicsAssetNamelessBone

// The physics asset editor and the constraint details panel compute the default parent frame of any constraint. A
// constraint bone that the preview mesh does not have must give the identity transform and a warning (UE-400439).
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FConstraintInstanceMissingBoneParentTransformTest, "System.Engine.Physics.ConstraintInstance.MissingBoneParentTransform", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FConstraintInstanceMissingBoneParentTransformTest::RunTest(const FString& Parameters)
{
	using namespace UE::EditorTests::PhysicsAssetNamelessBone;

	const FName RootBoneName(TEXT("Root"));
	const FName ChildBoneName(TEXT("Child"));
	const FName MissingBoneName(TEXT("MissingBone"));

	TStrongObjectPtr<USkeletalMesh> SkeletalMesh(CreatePhysicsTestSkeletalMesh({RootBoneName, ChildBoneName}));
	TStrongObjectPtr<UPhysicsAsset> PhysicsAsset(NewObject<UPhysicsAsset>(GetTransientPackage(), NAME_None, RF_Transient));
	PhysicsAsset->SetPreviewMesh(SkeletalMesh.Get(), /*bMarkAsDirty*/ false);

	AddExpectedMessagePlain(
		FString::Printf(TEXT("Cannot find bone %s or bone %s in preview mesh %s"), *ChildBoneName.ToString(), *MissingBoneName.ToString(), *SkeletalMesh->GetPathName()),
		ELogVerbosity::Warning, EAutomationExpectedMessageFlags::Contains, 1);

	FConstraintInstance ConstraintInstance;
	ConstraintInstance.ConstraintBone1 = ChildBoneName;
	ConstraintInstance.ConstraintBone2 = MissingBoneName;
	const FTransform MissingBoneParentTransform = ConstraintInstance.CalculateDefaultParentTransform(PhysicsAsset.Get());
	UTEST_TRUE("A missing parent bone gives the identity transform", MissingBoneParentTransform.Equals(FTransform::Identity));

	ConstraintInstance.ConstraintBone2 = RootBoneName;
	const FTransform ParentTransform = ConstraintInstance.CalculateDefaultParentTransform(PhysicsAsset.Get());
	UTEST_TRUE("Two bones of the mesh give the child transform relative to the parent", ParentTransform.Equals(FTransform(FVector(0.0, 0.0, 10.0))));

	return true;
}

// A mesh whose root bone has no name must not give a body named None, or a constraint to None. A constraint to None
// crashed in FConstraintInstance::SnapTransformsToDefault (UE-400439).
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FPhysicsAssetUtilsNamelessRootBoneTest, "System.Engine.Physics.PhysicsAssetUtils.NamelessRootBone", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FPhysicsAssetUtilsNamelessRootBoneTest::RunTest(const FString& Parameters)
{
	using namespace UE::EditorTests::PhysicsAssetNamelessBone;

	const FName ChildBoneName(TEXT("Child"));

	// FReferenceSkeleton warns each time it maps the bone with no name
	AddExpectedMessagePlain(TEXT("Bone with no name detected"), ELogVerbosity::Warning, EAutomationExpectedMessageFlags::Contains, -1);
	// The test mesh has no USkeleton. The overlap check in CreateFromSkeletalMesh gives the mesh to a component, which warns.
	AddExpectedMessagePlain(TEXT("has no skeleton. This needs to fixed before an animation can be set"), ELogVerbosity::Warning, EAutomationExpectedMessageFlags::Contains, -1);
	// CreateFromSkeletalMesh can run the body creation twice, so expect the warning one or more times
	AddExpectedMessagePlain(TEXT("Skipped bone 0 because it has no name"), ELogVerbosity::Warning, EAutomationExpectedMessageFlags::Contains, 0);

	TStrongObjectPtr<USkeletalMesh> SkeletalMesh(CreatePhysicsTestSkeletalMesh({NAME_None, ChildBoneName}));
	TStrongObjectPtr<UPhysicsAsset> PhysicsAsset(NewObject<UPhysicsAsset>(GetTransientPackage(), NAME_None, RF_Transient));

	FText ErrorMessage;
	const bool bCreated = FPhysicsAssetUtils::CreateFromSkeletalMesh(PhysicsAsset.Get(), SkeletalMesh.Get(), MakeNamelessBoneCreateParams(), ErrorMessage, /*bSetToMesh*/ false, /*bShowProgress*/ false);
	UTEST_TRUE("CreateFromSkeletalMesh succeeds", bCreated);

	UTEST_EQUAL("Only the child bone gets a body", PhysicsAsset->SkeletalBodySetups.Num(), 1);
	UTEST_NOT_NULL("The body setup is valid", PhysicsAsset->SkeletalBodySetups[0].Get());
	UTEST_TRUE("The body uses the child bone", PhysicsAsset->SkeletalBodySetups[0]->BoneName == ChildBoneName);
	// The child has no parent with a body, so it gets no constraint
	UTEST_EQUAL("No constraint is created", PhysicsAsset->ConstraintSetup.Num(), 0);

	return true;
}

// The parent walk must skip a bone with no name in the middle of a chain and constrain its child to the next named
// parent (UE-400439).
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FPhysicsAssetUtilsNamelessMiddleBoneTest, "System.Engine.Physics.PhysicsAssetUtils.NamelessMiddleBone", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FPhysicsAssetUtilsNamelessMiddleBoneTest::RunTest(const FString& Parameters)
{
	using namespace UE::EditorTests::PhysicsAssetNamelessBone;

	const FName RootBoneName(TEXT("Root"));
	const FName ChildBoneName(TEXT("Child"));

	// FReferenceSkeleton warns each time it maps the bone with no name
	AddExpectedMessagePlain(TEXT("Bone with no name detected"), ELogVerbosity::Warning, EAutomationExpectedMessageFlags::Contains, -1);
	// The test mesh has no USkeleton. The overlap check in CreateFromSkeletalMesh gives the mesh to a component, which warns.
	AddExpectedMessagePlain(TEXT("has no skeleton. This needs to fixed before an animation can be set"), ELogVerbosity::Warning, EAutomationExpectedMessageFlags::Contains, -1);
	// CreateFromSkeletalMesh can run the body creation twice, so expect the warning one or more times
	AddExpectedMessagePlain(TEXT("Skipped bone 1 because it has no name"), ELogVerbosity::Warning, EAutomationExpectedMessageFlags::Contains, 0);

	TStrongObjectPtr<USkeletalMesh> SkeletalMesh(CreatePhysicsTestSkeletalMesh({RootBoneName, NAME_None, ChildBoneName}));
	TStrongObjectPtr<UPhysicsAsset> PhysicsAsset(NewObject<UPhysicsAsset>(GetTransientPackage(), NAME_None, RF_Transient));

	FText ErrorMessage;
	const bool bCreated = FPhysicsAssetUtils::CreateFromSkeletalMesh(PhysicsAsset.Get(), SkeletalMesh.Get(), MakeNamelessBoneCreateParams(), ErrorMessage, /*bSetToMesh*/ false, /*bShowProgress*/ false);
	UTEST_TRUE("CreateFromSkeletalMesh succeeds", bCreated);

	UTEST_EQUAL("The root bone and the child bone get a body", PhysicsAsset->SkeletalBodySetups.Num(), 2);
	UTEST_TRUE("The root bone has a body", PhysicsAsset->FindBodyIndex(RootBoneName) != INDEX_NONE);
	UTEST_TRUE("The child bone has a body", PhysicsAsset->FindBodyIndex(ChildBoneName) != INDEX_NONE);
	for (const USkeletalBodySetup* BodySetup : PhysicsAsset->SkeletalBodySetups)
	{
		UTEST_NOT_NULL("Each body setup is valid", BodySetup);
		UTEST_TRUE("No body uses the bone with no name", BodySetup->BoneName != NAME_None);
	}

	UTEST_EQUAL("One constraint is created", PhysicsAsset->ConstraintSetup.Num(), 1);
	const UPhysicsConstraintTemplate* const ConstraintTemplate = PhysicsAsset->ConstraintSetup[0];
	UTEST_NOT_NULL("The constraint template is valid", ConstraintTemplate);
	UTEST_TRUE("The constraint child bone is the child bone", ConstraintTemplate->DefaultInstance.ConstraintBone1 == ChildBoneName);
	UTEST_TRUE("The constraint parent bone skips the bone with no name", ConstraintTemplate->DefaultInstance.ConstraintBone2 == RootBoneName);

	// The child is 10 units above the bone with no name, which is 10 units above the root. An identity frame here means
	// that CalculateDefaultParentTransform did not find the bones and used its fallback.
	const FVector ParentFrameLocation = ConstraintTemplate->DefaultInstance.GetRefFrame(EConstraintFrame::Frame2).GetLocation();
	UTEST_TRUE("The parent frame is at the child location relative to the root", ParentFrameLocation.Equals(FVector(0.0, 0.0, 20.0)));

	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
