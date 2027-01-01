// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#if WITH_DEV_AUTOMATION_TESTS

#include "Animation/ReferenceSkeletonModifier.h"
#include "Misc/AutomationTest.h"
#include "ReferenceSkeleton.h"
#include "SkeletonModifier.h"
#include "UObject/Package.h"
#include "UObject/StrongObjectPtr.h"

namespace UE::SkeletalMeshModifiers::Tests::SkeletonModifierNamelessBone
{
	// Creates a modifier that edits a reference skeleton with two bones: Root and its child Child.
	static TStrongObjectPtr<USkeletonModifier> CreateNamelessBoneTestModifier()
	{
		FReferenceSkeleton ReferenceSkeleton;
		{
			// The modifier rebuilds the reference skeleton in its destructor, so close its scope before the skeleton is used
			FReferenceSkeletonModifier ReferenceSkeletonModifier(ReferenceSkeleton, nullptr);
			ReferenceSkeletonModifier.Add(FMeshBoneInfo(TEXT("Root"), TEXT("Root"), INDEX_NONE), FTransform::Identity);
			ReferenceSkeletonModifier.Add(FMeshBoneInfo(TEXT("Child"), TEXT("Child"), 0), FTransform(FVector(0.0, 0.0, 10.0)));
		}

		TStrongObjectPtr<USkeletonModifier> SkeletonModifier(NewObject<USkeletonModifier>(GetTransientPackage(), NAME_None, RF_Transient));
		SkeletonModifier->SetReferenceSkeleton(ReferenceSkeleton);
		return SkeletonModifier;
	}

	static TArray<FName> GetNamelessBoneTestRawBoneNames(const USkeletonModifier& SkeletonModifier)
	{
		TArray<FName> BoneNames;
		for (const FMeshBoneInfo& BoneInfo : SkeletonModifier.GetReferenceSkeleton().GetRawRefBoneInfo())
		{
			BoneNames.Add(BoneInfo.Name);
		}
		return BoneNames;
	}
} // namespace UE::SkeletalMeshModifiers::Tests::SkeletonModifierNamelessBone

// FReferenceSkeleton::FindBoneIndex never finds NAME_None, so a check for an existing bone does not reject a bone with no
// name. A skeleton with such a bone later crashes physics asset creation (UE-400439).
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSkeletonModifierAddBonesNoNameTest, "MeshModeling.SkeletonModifier.AddBonesRejectsNoName", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FSkeletonModifierAddBonesNoNameTest::RunTest(const FString& Parameters)
{
	using namespace UE::SkeletalMeshModifiers::Tests::SkeletonModifierNamelessBone;

	const FName RootBoneName(TEXT("Root"));
	const FName NewBoneName(TEXT("NewBone"));

	AddExpectedErrorPlain(TEXT("Skeleton Modifier - Add: Cannot add bone with no name."), EAutomationExpectedErrorFlags::Contains, 3);
	// Match only the start of the message, so that a fix of the spelling in the message does not break the test
	AddExpectedErrorPlain(TEXT("Skeleton Modifier - Add: None of the provided names is"), EAutomationExpectedErrorFlags::Contains, 1);

	{
		TStrongObjectPtr<USkeletonModifier> SkeletonModifier = CreateNamelessBoneTestModifier();
		const TArray<FName> BoneNamesBefore = GetNamelessBoneTestRawBoneNames(*SkeletonModifier);

		const bool bAdded = SkeletonModifier->AddBones({NAME_None}, {RootBoneName}, {FTransform::Identity});
		UTEST_FALSE("AddBones fails when its only bone has no name", bAdded);
		UTEST_TRUE("AddBones leaves the reference skeleton unchanged", GetNamelessBoneTestRawBoneNames(*SkeletonModifier) == BoneNamesBefore);
	}

	{
		TStrongObjectPtr<USkeletonModifier> SkeletonModifier = CreateNamelessBoneTestModifier();
		TArray<FName> ExpectedBoneNames = GetNamelessBoneTestRawBoneNames(*SkeletonModifier);
		ExpectedBoneNames.Add(NewBoneName);

		const bool bAdded = SkeletonModifier->AddBones({NAME_None, NewBoneName}, {RootBoneName}, {FTransform::Identity});
		UTEST_TRUE("AddBones adds the bones that have a name", bAdded);
		UTEST_TRUE("AddBones skips the bone with no name", GetNamelessBoneTestRawBoneNames(*SkeletonModifier) == ExpectedBoneNames);
	}

	{
		// A skipped entry does not get an index, so a parent among the new bones must not be found by its input index
		const FName NewChildBoneName(TEXT("NewChild"));
		TStrongObjectPtr<USkeletonModifier> SkeletonModifier = CreateNamelessBoneTestModifier();

		const bool bAdded = SkeletonModifier->AddBones({NAME_None, NewBoneName, NewChildBoneName}, {RootBoneName, RootBoneName, NewBoneName}, {FTransform::Identity});
		UTEST_TRUE("AddBones adds the bones that have a name", bAdded);

		const FReferenceSkeleton& ReferenceSkeleton = SkeletonModifier->GetReferenceSkeleton();
		const int32 NewBoneIndex = ReferenceSkeleton.FindRawBoneIndex(NewBoneName);
		const int32 NewChildBoneIndex = ReferenceSkeleton.FindRawBoneIndex(NewChildBoneName);
		UTEST_TRUE("AddBones adds the new bone", NewBoneIndex != INDEX_NONE);
		UTEST_TRUE("AddBones adds the new child bone", NewChildBoneIndex != INDEX_NONE);
		UTEST_EQUAL("The new child bone has the new bone as parent", ReferenceSkeleton.GetRawParentIndex(NewChildBoneIndex), NewBoneIndex);
	}

	return true;
}

// AddBones checks each name against the skeleton before it adds any bone. A name repeated in the input then reached the
// check in FReferenceSkeleton::Add, which crashed the editor.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSkeletonModifierAddBonesRepeatedNameTest, "MeshModeling.SkeletonModifier.AddBonesSkipsRepeatedName", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FSkeletonModifierAddBonesRepeatedNameTest::RunTest(const FString& Parameters)
{
	using namespace UE::SkeletalMeshModifiers::Tests::SkeletonModifierNamelessBone;

	const FName RootBoneName(TEXT("Root"));
	const FName NewBoneName(TEXT("NewBone"));

	TStrongObjectPtr<USkeletonModifier> SkeletonModifier = CreateNamelessBoneTestModifier();
	TArray<FName> ExpectedBoneNames = GetNamelessBoneTestRawBoneNames(*SkeletonModifier);
	ExpectedBoneNames.Add(NewBoneName);

	// FName equality ignores case, as the check in FReferenceSkeleton::Add does, so a repeat in another case is also skipped
	const bool bAdded = SkeletonModifier->AddBones({NewBoneName, NewBoneName, FName(TEXT("newbone"))}, {RootBoneName}, {FTransform::Identity});
	UTEST_TRUE("AddBones adds the first entry of a repeated name", bAdded);
	UTEST_TRUE("AddBones adds the repeated name once", GetNamelessBoneTestRawBoneNames(*SkeletonModifier) == ExpectedBoneNames);

	return true;
}

// A rename to NAME_None, or to a name that sanitizes to NAME_None, must not give a bone no name (UE-400439).
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSkeletonModifierRenameBonesNoNameTest, "MeshModeling.SkeletonModifier.RenameBonesRejectsNoName", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FSkeletonModifierRenameBonesNoNameTest::RunTest(const FString& Parameters)
{
	using namespace UE::SkeletalMeshModifiers::Tests::SkeletonModifierNamelessBone;

	const FName RootBoneName(TEXT("Root"));
	const FName ChildBoneName(TEXT("Child"));
	const FName RenamedBoneName(TEXT("Renamed"));
	// GetUniqueName replaces every character that is not a letter, a digit, '_' or '#'. With no valid character left, it returns NAME_None.
	const FName NoValidCharacterName(TEXT("--"));

	AddExpectedErrorPlain(TEXT("Skeleton Modifier - Rename: cannot rename Child with None."), EAutomationExpectedErrorFlags::Contains, 1);
	AddExpectedErrorPlain(TEXT("Skeleton Modifier - Rename: cannot rename Child with --."), EAutomationExpectedErrorFlags::Contains, 1);
	AddExpectedErrorPlain(TEXT("Skeleton Modifier - Rename: cannot rename Root with None."), EAutomationExpectedErrorFlags::Contains, 1);
	AddExpectedErrorPlain(TEXT("Skeleton Modifier - Rename: No bone has been renamed."), EAutomationExpectedErrorFlags::Contains, 2);

	{
		TStrongObjectPtr<USkeletonModifier> SkeletonModifier = CreateNamelessBoneTestModifier();
		const TArray<FName> BoneNamesBefore = GetNamelessBoneTestRawBoneNames(*SkeletonModifier);

		const bool bRenamed = SkeletonModifier->RenameBones({ChildBoneName}, {NAME_None});
		UTEST_FALSE("RenameBones fails when its only new name is None", bRenamed);
		UTEST_TRUE("RenameBones to None leaves the reference skeleton unchanged", GetNamelessBoneTestRawBoneNames(*SkeletonModifier) == BoneNamesBefore);
	}

	{
		TStrongObjectPtr<USkeletonModifier> SkeletonModifier = CreateNamelessBoneTestModifier();
		const TArray<FName> BoneNamesBefore = GetNamelessBoneTestRawBoneNames(*SkeletonModifier);

		const bool bRenamed = SkeletonModifier->RenameBones({ChildBoneName}, {NoValidCharacterName});
		UTEST_FALSE("RenameBones fails when its only new name has no valid character", bRenamed);
		UTEST_TRUE("RenameBones to a name with no valid character leaves the reference skeleton unchanged", GetNamelessBoneTestRawBoneNames(*SkeletonModifier) == BoneNamesBefore);
	}

	{
		TStrongObjectPtr<USkeletonModifier> SkeletonModifier = CreateNamelessBoneTestModifier();
		const TArray<FName> ExpectedBoneNames = {RootBoneName, RenamedBoneName};

		const bool bRenamed = SkeletonModifier->RenameBones({RootBoneName, ChildBoneName}, {NAME_None, RenamedBoneName});
		UTEST_TRUE("RenameBones renames the bones that get a valid name", bRenamed);
		UTEST_TRUE("RenameBones skips the bone with the new name None", GetNamelessBoneTestRawBoneNames(*SkeletonModifier) == ExpectedBoneNames);
	}

	return true;
}

// FReferenceSkeleton::Rename does nothing, with no result, if it cannot find the old bone or if the new name is in use.
// RenameBones must count the bones that it renames, and return false when it renames none.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSkeletonModifierRenameBonesResultTest, "MeshModeling.SkeletonModifier.RenameBonesReturnsFalseWhenNothingRenamed", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FSkeletonModifierRenameBonesResultTest::RunTest(const FString& Parameters)
{
	using namespace UE::SkeletalMeshModifiers::Tests::SkeletonModifierNamelessBone;

	const FName RootBoneName(TEXT("Root"));
	const FName ChildBoneName(TEXT("Child"));
	const FName MissingBoneName(TEXT("Missing"));
	const FName RenamedBoneName(TEXT("Renamed"));

	AddExpectedErrorPlain(TEXT("Skeleton Modifier - Rename: No bone has been renamed."), EAutomationExpectedErrorFlags::Contains, 2);

	{
		TStrongObjectPtr<USkeletonModifier> SkeletonModifier = CreateNamelessBoneTestModifier();
		const TArray<FName> BoneNamesBefore = GetNamelessBoneTestRawBoneNames(*SkeletonModifier);

		const bool bRenamed = SkeletonModifier->RenameBones({MissingBoneName}, {RenamedBoneName});
		UTEST_FALSE("RenameBones fails when the old bone does not exist", bRenamed);
		UTEST_TRUE("RenameBones of a missing bone leaves the reference skeleton unchanged", GetNamelessBoneTestRawBoneNames(*SkeletonModifier) == BoneNamesBefore);
	}

	{
		// GetUniqueName accepts a name that differs only in case from another bone, but FReferenceSkeleton::Rename rejects it
		TStrongObjectPtr<USkeletonModifier> SkeletonModifier = CreateNamelessBoneTestModifier();

		const bool bRenamed = SkeletonModifier->RenameBones({ChildBoneName}, {FName(TEXT("root"))});
		UTEST_FALSE("RenameBones fails when the new name differs only in case from another bone", bRenamed);

		const TArray<FMeshBoneInfo>& BoneInfos = SkeletonModifier->GetReferenceSkeleton().GetRawRefBoneInfo();
		UTEST_EQUAL("RenameBones keeps the bone count", BoneInfos.Num(), 2);
		UTEST_TRUE("RenameBones keeps the root name", BoneInfos[0].Name.IsEqual(RootBoneName, ENameCase::CaseSensitive));
		UTEST_TRUE("RenameBones keeps the child name", BoneInfos[1].Name.IsEqual(ChildBoneName, ENameCase::CaseSensitive));
	}

	{
		TStrongObjectPtr<USkeletonModifier> SkeletonModifier = CreateNamelessBoneTestModifier();
		const TArray<FName> ExpectedBoneNames = {RootBoneName, RenamedBoneName};

		const bool bRenamed = SkeletonModifier->RenameBones({ChildBoneName}, {RenamedBoneName});
		UTEST_TRUE("RenameBones succeeds for a valid new name", bRenamed);
		UTEST_TRUE("RenameBones gives the bone its new name", GetNamelessBoneTestRawBoneNames(*SkeletonModifier) == ExpectedBoneNames);
	}

	{
		// FName equality ignores case, so compare the names with ENameCase::CaseSensitive
		const FName LowerCaseChildBoneName(TEXT("child"));
		TStrongObjectPtr<USkeletonModifier> SkeletonModifier = CreateNamelessBoneTestModifier();

		const bool bRenamed = SkeletonModifier->RenameBones({ChildBoneName}, {LowerCaseChildBoneName});
		UTEST_TRUE("RenameBones succeeds for a change of case only", bRenamed);
		UTEST_TRUE("RenameBones changes the case of the name", SkeletonModifier->GetReferenceSkeleton().GetRawRefBoneInfo()[1].Name.IsEqual(LowerCaseChildBoneName, ENameCase::CaseSensitive));
	}

	{
		// GetUniqueName finds the old name in use, so the bone gets a number
		TStrongObjectPtr<USkeletonModifier> SkeletonModifier = CreateNamelessBoneTestModifier();
		const TArray<FName> ExpectedBoneNames = {RootBoneName, FName(TEXT("Child1"))};

		const bool bRenamed = SkeletonModifier->RenameBones({ChildBoneName}, {ChildBoneName});
		UTEST_TRUE("RenameBones to the old name gives a unique name", bRenamed);
		UTEST_TRUE("RenameBones to the old name adds a number", GetNamelessBoneTestRawBoneNames(*SkeletonModifier) == ExpectedBoneNames);
	}

	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
