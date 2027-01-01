// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Animation/BlendSpace1D.h"
#include "Animation/BoneReference.h"
#include "Animation/Skeleton.h"
#include "BoneContainer.h"
#include "Misc/AutomationTest.h"
#include "ReferenceSkeleton.h"
#include "UObject/Package.h"
#include "UObject/StrongObjectPtr.h"
#include "UObject/UnrealType.h"

#if WITH_DEV_AUTOMATION_TESTS

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FBoneReferenceLookupTest, "System.Engine.Animation.BoneReference.Lookup", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FBoneReferenceLookupTest::RunTest(const FString& Parameters)
{
	const FName StrippedName(TEXT("Stripped"));
	const FName PresentName(TEXT("Present"));

	TStrongObjectPtr<USkeleton> Skeleton(NewObject<USkeleton>(GetTransientPackage(), NAME_None, RF_Transient));
	{
		// The modifier rebuilds the reference skeleton in its destructor
		FReferenceSkeletonModifier SkeletonModifier(Skeleton.Get());
		SkeletonModifier.Add(FMeshBoneInfo(TEXT("Root"), TEXT("Root"), INDEX_NONE), FTransform::Identity);
		SkeletonModifier.Add(FMeshBoneInfo(StrippedName, StrippedName.ToString(), 0), FTransform::Identity);
		SkeletonModifier.Add(FMeshBoneInfo(PresentName, PresentName.ToString(), 0), FTransform::Identity);
	}

	// Without the bone at index 1, the bone at index 2 is at compact index 1
	const TArray<FBoneIndexType> RequiredBoneIndices = { 0, 2 };
	const FBoneContainer Container(RequiredBoneIndices, UE::Anim::FCurveFilterSettings(), *Skeleton.Get());
	if (!TestTrue(TEXT("The container is valid"), Container.IsValid()))
	{
		return false;
	}

	// Initialized with the container
	{
		FBoneReference Bone(PresentName);
		TestTrue(TEXT("A required bone is found"), Container.InitializeBoneReference(Bone));
		TestFalse(TEXT("The index is a mesh index"), (bool)Bone.bUseSkeletonIndex);
		TestTrue(TEXT("A required bone is contained"), Container.ContainsBoneReference(Bone));
		TestTrue(TEXT("A required bone has a cached compact index"), Bone.IsValidToEvaluate());
		TestEqual(TEXT("Skeleton index of a required bone"), Container.GetSkeletonPoseIndexFromBoneReference(Bone).GetInt(), 2);
		TestEqual(TEXT("Mesh index of a required bone"), Container.GetMeshPoseIndexFromBoneReference(Bone).GetInt(), 2);
		TestEqual(TEXT("Compact index of a required bone"), Container.GetCompactPoseIndexFromBoneReference(Bone).GetInt(), 1);

		TestFalse(TEXT("An empty container finds nothing"), FBoneContainer().InitializeBoneReference(Bone));
		TestFalse(TEXT("An empty container clears the index"), Bone.HasValidSetup() || Bone.IsValidToEvaluate());
	}
	{
		FBoneReference Bone(StrippedName);
		TestTrue(TEXT("A bone that isn't required is found"), Container.InitializeBoneReference(Bone));
		TestFalse(TEXT("A bone that isn't required isn't contained"), Container.ContainsBoneReference(Bone));
		TestEqual(TEXT("Mesh index of a bone that isn't required"), Container.GetMeshPoseIndexFromBoneReference(Bone).GetInt(), 1);
		TestEqual(TEXT("Compact index of a bone that isn't required"), Container.GetCompactPoseIndexFromBoneReference(Bone).GetInt(), (int32)INDEX_NONE);
	}
	{
		FBoneReference Bone(TEXT(" Present "));
		TestTrue(TEXT("Spaces around the name are ignored"), Container.InitializeBoneReference(Bone));
		TestEqual(TEXT("Spaces around the name are removed"), Bone.BoneName, PresentName);
	}
	for (const FName Name : { FName(TEXT("Missing")), FName() })
	{
		FBoneReference Bone(Name);
		TestFalse(TEXT("A missing bone isn't found"), Container.InitializeBoneReference(Bone));
		TestFalse(TEXT("A missing bone isn't contained"), Container.ContainsBoneReference(Bone));
		TestEqual(TEXT("Skeleton index of a missing bone"), Container.GetSkeletonPoseIndexFromBoneReference(Bone).GetInt(), (int32)INDEX_NONE);
		TestEqual(TEXT("Mesh index of a missing bone"), Container.GetMeshPoseIndexFromBoneReference(Bone).GetInt(), (int32)INDEX_NONE);
		TestEqual(TEXT("Compact index of a missing bone"), Container.GetCompactPoseIndexFromBoneReference(Bone).GetInt(), (int32)INDEX_NONE);
	}

	// Initialized with the skeleton
	{
		FBoneReference Bone(TEXT(" Present "));
		TestTrue(TEXT("The skeleton finds the bone"), USkeleton::InitializeBoneReference(Bone, Skeleton.Get()));
		TestTrue(TEXT("The index is a skeleton index"), (bool)Bone.bUseSkeletonIndex);
		TestFalse(TEXT("No compact index is cached"), Bone.IsValidToEvaluate());
		TestEqual(TEXT("Skeleton index from the skeleton"), Container.GetSkeletonPoseIndexFromBoneReference(Bone).GetInt(), 2);
		TestEqual(TEXT("Mesh index from the skeleton"), Container.GetMeshPoseIndexFromBoneReference(Bone).GetInt(), 2);
		TestEqual(TEXT("Compact index from the skeleton"), Container.GetCompactPoseIndexFromBoneReference(Bone).GetInt(), 1);

		TestFalse(TEXT("A null skeleton finds nothing"), USkeleton::InitializeBoneReference(Bone, nullptr));
		TestFalse(TEXT("A null skeleton clears the index"), Bone.HasValidSetup());

		FBoneReference Missing(TEXT("Missing"));
		TestFalse(TEXT("The skeleton doesn't find a missing bone"), USkeleton::InitializeBoneReference(Missing, Skeleton.Get()));
		TestEqual(TEXT("Compact index of a bone the skeleton doesn't have"), Container.GetCompactPoseIndexFromBoneReference(Missing).GetInt(), (int32)INDEX_NONE);
	}

	return true;
}

// Loads a saved asset that has bone references by their /Script/Engine path
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FBoneReferenceSavedAssetTest, "System.Engine.Animation.BoneReference.SavedAsset", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FBoneReferenceSavedAssetTest::RunTest(const FString& Parameters)
{
	UBlendSpace1D* BlendSpace = LoadObject<UBlendSpace1D>(nullptr, TEXT("/EditorTests/Animation/BS_BoneReferences.BS_BoneReferences"));
	if (!BlendSpace)
	{
		AddError(TEXT("The blend space didn't load"));
		return false;
	}

	const FArrayProperty* Property = FindFProperty<FArrayProperty>(UBlendSpace::StaticClass(), TEXT("ManualPerBoneOverrides"));
	if (!Property)
	{
		AddError(TEXT("UBlendSpace has no ManualPerBoneOverrides"));
		return false;
	}

	const TArray<FPerBoneInterpolation>& Overrides = *Property->ContainerPtrToValuePtr<TArray<FPerBoneInterpolation>>(BlendSpace);
	if (!TestEqual(TEXT("Number of overrides"), Overrides.Num(), 2))
	{
		return false;
	}
	TestEqual(TEXT("First bone"), Overrides[0].BoneReference.BoneName, FName(TEXT("spine_01")));
	TestEqual(TEXT("First speed"), Overrides[0].InterpolationSpeedPerSec, 2.0f);
	TestEqual(TEXT("Second bone"), Overrides[1].BoneReference.BoneName, FName(TEXT("Head Bone")));
	TestEqual(TEXT("Second speed"), Overrides[1].InterpolationSpeedPerSec, 3.5f);
	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
