// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#if WITH_LOW_LEVEL_TESTS

#include "Logging/LogScopedVerbosityOverride.h"
#include "ReferenceSkeleton.h"
#include "RenderAssetsLogs.h"
#include "Serialization/MemoryReader.h"
#include "Serialization/MemoryWriter.h"
#include "TestHarness.h"

namespace UE::RenderAssets::Tests
{

// Edits a reference skeleton, and rebuilds it with the given virtual bones when the edits are done
struct FTestReferenceSkeletonModifier : public FReferenceSkeletonModifierBase
{
	FTestReferenceSkeletonModifier(FReferenceSkeleton& InRefSkeleton, TConstArrayView<FDerivedBoneInfo> InVirtualBones = {})
		: FReferenceSkeletonModifierBase(InRefSkeleton)
		, VirtualBones(InVirtualBones)
	{
	}

	~FTestReferenceSkeletonModifier()
	{
		constexpr bool bRebuildNameMap = true;
		RefSkeleton.RebuildRefSkeleton(VirtualBones, bRebuildNameMap);
	}

	void AddBone(const TCHAR* Name, int32 ParentIndex, const FTransform& Pose = FTransform::Identity)
	{
		Add(FMeshBoneInfo(Name, Name, ParentIndex), Pose);
	}

private:
	TConstArrayView<FDerivedBoneInfo> VirtualBones;
};

// Root, with the turned Hip (which has Foot) and Hand below it
static void AddTestBones(FTestReferenceSkeletonModifier& Modifier)
{
	Modifier.AddBone(TEXT("Root"), INDEX_NONE);
	Modifier.AddBone(TEXT("Hip"), 0, FTransform(FRotator(0.0, 90.0, 0.0), FVector(10.0, 0.0, 0.0)));
	Modifier.AddBone(TEXT("Foot"), 1, FTransform(FVector(0.0, 0.0, -5.0)));
	Modifier.AddBone(TEXT("Hand"), 0, FTransform(FVector(0.0, 7.0, 0.0)));
}

// The bytes of a saved reference skeleton, written field by field in their order
static TArray<uint8> WriteReferenceSkeletonFields(TArray<FMeshBoneInfo> Bones, TArray<FTransform> Poses, TMap<FName, int32> NameToIndexMap, bool bWithEditorData)
{
	TArray<uint8> Bytes;
	FMemoryWriter Writer(Bytes);
	int32 NumBones = Bones.Num();
	Writer << NumBones;
	for (FMeshBoneInfo& Bone : Bones)
	{
		Writer << Bone.Name;
		Writer << Bone.ParentIndex;
#if WITH_EDITORONLY_DATA
		if (bWithEditorData)
		{
			Writer << Bone.ExportName;
		}
#endif
	}
	Writer << Poses;
	Writer << NameToIndexMap;
	return Bytes;
}

TEST_CASE("RenderAssets::ReferenceSkeleton::Virtual bones follow the raw bones", "[RenderAssets][ReferenceSkeleton]")
{
	const FDerivedBoneInfo HipToHand = { .Name = TEXT("HipToHand"), .SourceName = TEXT("Hip"), .TargetName = TEXT("Hand") };
	const FDerivedBoneInfo HipToNothing = { .Name = TEXT("HipToNothing"), .SourceName = TEXT("Hip"), .TargetName = TEXT("NoSuchBone") };
	const FDerivedBoneInfo HandToFoot = { .Name = TEXT("HandToFoot"), .SourceName = HipToHand.Name, .TargetName = TEXT("Foot") };
	const TArray<FDerivedBoneInfo> VirtualBones = { HipToHand, HipToNothing, HandToFoot };

	FReferenceSkeleton RefSkeleton;
	{
		FTestReferenceSkeletonModifier Modifier(RefSkeleton, VirtualBones);
		AddTestBones(Modifier);
	}

	SECTION("They are final bones only, and one whose target is missing is left out")
	{
		// Catches: virtual bones that end up in the saved raw bones, or indices that count a virtual bone that was left out
		CHECK(RefSkeleton.GetRawBoneNum() == 4);
		REQUIRE(RefSkeleton.GetNum() == 6);
		CHECK(RefSkeleton.FindRawBoneIndex(HipToHand.Name) == INDEX_NONE);
		CHECK(RefSkeleton.FindBoneIndex(HipToHand.Name) == 4);
		CHECK(RefSkeleton.FindBoneIndex(HandToFoot.Name) == 5);
		CHECK((RefSkeleton.GetRequiredVirtualBones() == TArray<FBoneIndexType>{ 4, 5 }));
	}

	SECTION("The parent is the source, and the pose is the target relative to it")
	{
		REQUIRE(RefSkeleton.GetNum() == 6);

		// Catches: a pose that ignores the parents' transforms
		CHECK(RefSkeleton.GetParentIndex(4) == 1);
		CHECK(RefSkeleton.GetRefBonePose()[4].GetTranslation().Equals(FVector(7.0, 10.0, 0.0), 1.e-4));

		// Catches: a virtual bone on another one that reads the pose of the wrong raw bone. Its parent is the other virtual
		// bone, whose pose is that of its target, Hand.
		CHECK(RefSkeleton.GetParentIndex(5) == 4);
		CHECK(RefSkeleton.GetRefBonePose()[5].GetTranslation().Equals(FVector(10.0, -7.0, -5.0), 1.e-4));

		REQUIRE(RefSkeleton.GetVirtualBoneRefData().Num() == 2);
		const FVirtualBoneRefData& RefData = RefSkeleton.GetVirtualBoneRefData()[1];
		CHECK(RefData.VBRefSkelIndex == 5);
		CHECK(RefData.SourceRefSkelIndex == 3);
		CHECK(RefData.TargetRefSkelIndex == 2);
	}

	SECTION("They are rebuilt after an edit of the raw bones")
	{
		{
			FTestReferenceSkeletonModifier Modifier(RefSkeleton, VirtualBones);
			Modifier.AddBone(TEXT("Head"), 0);
			Modifier.UpdateRefPoseTransform(3, FTransform(FVector(0.0, 9.0, 0.0)));
		}

		// Catches: an edit that leaves the virtual bones at the index or the pose they had before it
		REQUIRE(RefSkeleton.GetNum() == 7);
		CHECK(RefSkeleton.FindBoneIndex(TEXT("Head")) == 4);
		CHECK(RefSkeleton.FindBoneIndex(HipToHand.Name) == 5);
		CHECK(RefSkeleton.GetRefBonePose()[5].GetTranslation().Equals(FVector(9.0, 10.0, 0.0), 1.e-4));
	}

#if WITH_EDITORONLY_DATA
	SECTION("Removing bones by name keeps parents, and drops the virtual bones that lost their target")
	{
		// Catches: removing a bone that still has a child, or a virtual bone that points to a removed bone
		CHECK(RefSkeleton.RemoveBonesByName(VirtualBones, { TEXT("Root"), TEXT("Foot") }) == TArray<int32>{ 2 });
		CHECK(RefSkeleton.GetRawBoneNum() == 3);
		CHECK(RefSkeleton.FindBoneIndex(TEXT("Hand")) == 2);
		CHECK(RefSkeleton.FindBoneIndex(HipToHand.Name) == 3);
		CHECK(RefSkeleton.FindBoneIndex(HandToFoot.Name) == INDEX_NONE);
		CHECK(RefSkeleton.GetNum() == 4);
	}
#endif

	SECTION("A rebuild without virtual bones removes them")
	{
		// Catches: virtual bones of the previous skeleton staying on a mesh
		RefSkeleton.RebuildRefSkeleton({}, /*bRebuildNameMap*/ false);
		CHECK(RefSkeleton.GetNum() == 4);
		CHECK(RefSkeleton.FindBoneIndex(HipToHand.Name) == INDEX_NONE);
		CHECK(RefSkeleton.GetRequiredVirtualBones().IsEmpty());
		CHECK(RefSkeleton.GetVirtualBoneRefData().IsEmpty());
	}
}

TEST_CASE("RenderAssets::ReferenceSkeleton::Edits keep the hierarchy valid and the other bones in place", "[RenderAssets][ReferenceSkeleton]")
{
	const TArray<FDerivedBoneInfo> VirtualBones = { { .Name = TEXT("FootToHand"), .SourceName = TEXT("Foot"), .TargetName = TEXT("Hand") } };
	FReferenceSkeleton RefSkeleton;
	{
		FTestReferenceSkeletonModifier Modifier(RefSkeleton, VirtualBones);
		AddTestBones(Modifier);
	}
	const FTransform FootAbsolute = RefSkeleton.GetRawBoneAbsoluteTransform(2);
	const FTransform HandAbsolute = RefSkeleton.GetRawBoneAbsoluteTransform(3);

	// Fills the lazy branch cache that each edit has to invalidate
	TArray<int32> Descendants;
	RefSkeleton.GetRawChildrenIndicesRecursiveCached(0, Descendants);

	SECTION("Queries see the hierarchy")
	{
		// Catches: a branch that stops at the first child, or that runs into the next branch
		CHECK(Descendants == TArray<int32>{ 1, 2, 3 });
		Descendants.Reset();
		RefSkeleton.GetRawChildrenIndicesRecursiveCached(1, Descendants);
		CHECK(Descendants == TArray<int32>{ 2 });

		// Catches: virtual bones missing from the final children, or present in the raw ones
		TArray<int32> Children;
		CHECK(RefSkeleton.GetDirectChildBones(2, Children) == 1);
		CHECK(Children == TArray<int32>{ 4 });
		CHECK(RefSkeleton.GetRawDirectChildBones(2, Children) == 0);

		// Catches: a sibling branch taken for an ancestor
		CHECK(RefSkeleton.BoneIsChildOf(2, 0));
		CHECK(!RefSkeleton.BoneIsChildOf(3, 1));
		CHECK(RefSkeleton.GetDepthBetweenBones(2, 0) == 2);
		CHECK(RefSkeleton.GetDepthBetweenBones(3, 1) == INDEX_NONE);
	}

	SECTION("An open edit sees the bones it is about to change")
	{
		FTestReferenceSkeletonModifier Modifier(RefSkeleton, VirtualBones);

		// Catches: an edit that reads the final bones, so it changes a virtual bone or uses an index that isn't a raw one
		REQUIRE(Modifier.GetRefBoneInfo().Num() == 4);
		CHECK(Modifier.GetRefBoneInfo()[3].Name == FName(TEXT("Hand")));
	}

	SECTION("The data size counts the raw and the final bones")
	{
		// Catches: a memory report that misses the bone arrays. There are 4 raw and 5 final bones.
		CHECK(RefSkeleton.GetDataSize() >= 9 * (sizeof(FMeshBoneInfo) + sizeof(FTransform)));
		CHECK(FReferenceSkeleton().GetDataSize() == 0);
	}

	SECTION("Absolute transforms include all parents")
	{
		// Catches: parents applied in the wrong order, or a list and a single bone that disagree
		CHECK(FootAbsolute.GetTranslation().Equals(FVector(10.0, 0.0, -5.0), 1.e-4));
		TArray<FTransform> Transforms;
		RefSkeleton.GetRawBoneAbsoluteTransforms(Transforms);
		REQUIRE(Transforms.Num() == 4);
		CHECK(Transforms[2].Equals(FootAbsolute, 1.e-4));

		// Catches: a virtual bone that isn't where its target is
		RefSkeleton.GetBoneAbsoluteTransforms(Transforms);
		REQUIRE(Transforms.Num() == 5);
		CHECK(Transforms[4].Equals(HandAbsolute, 1.e-4));
		CHECK(RefSkeleton.GetBoneAbsoluteTransform(4).Equals(HandAbsolute, 1.e-4));
	}

	SECTION("A removed bone hands its children to its parent")
	{
		{
			FTestReferenceSkeletonModifier Modifier(RefSkeleton, VirtualBones);
			Modifier.Remove(TEXT("Hip"), /*bRemoveChildren*/ false);

			// Catches: a name map that is stale while the edit is still open
			CHECK(Modifier.FindBoneIndex(TEXT("Hand")) == 2);
		}

		// Catches: children that are lost, or that jump because they keep a pose relative to the removed bone
		REQUIRE((RefSkeleton.GetRawRefBoneNames() == TArray<FName>{ TEXT("Root"), TEXT("Foot"), TEXT("Hand") }));
		CHECK(RefSkeleton.GetRawParentIndex(1) == 0);
		CHECK(RefSkeleton.GetRawParentIndex(2) == 0);
		CHECK(RefSkeleton.GetRawBoneAbsoluteTransform(1).Equals(FootAbsolute, 1.e-4));

		// Catches: a branch cache from before the edit
		Descendants.Reset();
		RefSkeleton.GetRawChildrenIndicesRecursiveCached(0, Descendants);
		CHECK(Descendants == TArray<int32>{ 1, 2 });
	}

	SECTION("A bone removed with its children takes the whole branch")
	{
		{
			FTestReferenceSkeletonModifier Modifier(RefSkeleton, VirtualBones);
			Modifier.Remove(TEXT("Hip"), /*bRemoveChildren*/ true);
		}

		// Catches: an orphan with the index of a removed parent, or a virtual bone without its source
		REQUIRE((RefSkeleton.GetRawRefBoneNames() == TArray<FName>{ TEXT("Root"), TEXT("Hand") }));
		CHECK(RefSkeleton.GetRawParentIndex(1) == 0);
		CHECK(RefSkeleton.FindRawBoneIndex(TEXT("Hand")) == 1);
		CHECK(RefSkeleton.GetNum() == 2);
	}

	SECTION("A bone can be renamed, but not to a name that is taken")
	{
		{
			FTestReferenceSkeletonModifier Modifier(RefSkeleton, VirtualBones);
			Modifier.Rename(TEXT("Hip"), TEXT("Pelvis"));
			Modifier.Rename(TEXT("Foot"), TEXT("Hand"));
		}

		// Catches: two bones with one name, or an old name that still finds the bone
		CHECK((RefSkeleton.GetRawRefBoneNames() == TArray<FName>{ TEXT("Root"), TEXT("Pelvis"), TEXT("Foot"), TEXT("Hand") }));
		CHECK(RefSkeleton.FindRawBoneIndex(TEXT("Pelvis")) == 1);
		CHECK(RefSkeleton.FindRawBoneIndex(TEXT("Hip")) == INDEX_NONE);
	}

	SECTION("A new parent moves the bone behind it, and no bone gets a descendant as parent")
	{
		{
			FTestReferenceSkeletonModifier Modifier(RefSkeleton, VirtualBones);
			CHECK(Modifier.SetParent(TEXT("Foot"), TEXT("Hand")) == 3);

			// The refused parent is logged as an error
			LOG_SCOPE_VERBOSITY_OVERRIDE(LogSkeletalMesh, ELogVerbosity::NoLogging);
			CHECK(Modifier.SetParent(TEXT("Hand"), TEXT("Foot")) == INDEX_NONE);
		}

		// Catches: a child stored before its parent, which every loop over the bones relies on not to happen
		REQUIRE((RefSkeleton.GetRawRefBoneNames() == TArray<FName>{ TEXT("Root"), TEXT("Hip"), TEXT("Hand"), TEXT("Foot") }));
		CHECK(RefSkeleton.GetRawParentIndex(2) == 0);
		CHECK(RefSkeleton.GetRawParentIndex(3) == 2);

		// Catches: a bone that jumps because it keeps the pose relative to its old parent
		CHECK(RefSkeleton.GetRawBoneAbsoluteTransform(3).Equals(FootAbsolute, 1.e-4));
	}
}

#if WITH_EDITORONLY_DATA
TEST_CASE("RenderAssets::ReferenceSkeleton::Duplicate bones are removed", "[RenderAssets][ReferenceSkeleton]")
{
	const TArray<FDerivedBoneInfo> VirtualBones = { { .Name = TEXT("SpineToHand"), .SourceName = TEXT("Spine"), .TargetName = TEXT("Hand") } };
	TArray<FBoneIndexType> DuplicateBones = { 77 };

	SECTION("The later bone with the same name goes, and the reference skeleton is rebuilt")
	{
		// A reference skeleton can't be given a duplicate by an edit, only by a package that was saved with one
		TArray<FMeshBoneInfo> Bones;
		Bones.Emplace(TEXT("Root"), TEXT("Root"), INDEX_NONE);
		Bones.Emplace(TEXT("Spine"), TEXT("Spine"), 0);
		Bones.Emplace(TEXT("Arm"), TEXT("Arm"), 1);
		Bones.Emplace(TEXT("Spine"), TEXT("Spine"), 0);
		Bones.Emplace(TEXT("Hand"), TEXT("Hand"), 2);
		TArray<FTransform> Poses;
		Poses.Init(FTransform::Identity, Bones.Num());
		Poses[1].SetTranslation(FVector(1.0, 0.0, 0.0));
		Poses[3].SetTranslation(FVector(2.0, 0.0, 0.0));
		Poses[4].SetTranslation(FVector(3.0, 0.0, 0.0));
		const TMap<FName, int32> NameToIndexMap = { { TEXT("Root"), 0 }, { TEXT("Spine"), 3 }, { TEXT("Arm"), 2 }, { TEXT("Hand"), 4 } };
		const TArray<uint8> Bytes = WriteReferenceSkeletonFields(Bones, Poses, NameToIndexMap, /*bWithEditorData*/ false);

		FReferenceSkeleton RefSkeleton;
		FMemoryReader Reader(Bytes);
		Reader.SetFilterEditorOnly(true);
		Reader << RefSkeleton;
		REQUIRE(RefSkeleton.GetRawBoneNum() == 5);

		{
			// Each duplicate is logged as a warning
			LOG_SCOPE_VERBOSITY_OVERRIDE(LogSkeletalMesh, ELogVerbosity::NoLogging);
			RefSkeleton.RemoveDuplicateBones(TEXT("TestMesh"), VirtualBones, DuplicateBones);
		}

		// Catches: wrong removed indices, which the mesh uses to fix the bone lists of its LODs
		CHECK((DuplicateBones == TArray<FBoneIndexType>{ 3 }));

		// Catches: removing the first of the two bones, which the other bones have as parent
		REQUIRE(RefSkeleton.GetRawBoneNum() == 4);
		CHECK(RefSkeleton.GetRawRefBonePose()[1].GetTranslation().Equals(FVector(1.0, 0.0, 0.0)));
		CHECK(RefSkeleton.GetRawParentIndex(2) == 1);
		CHECK(RefSkeleton.GetRawParentIndex(3) == 2);

		// Catches: a name map or final bones that still have the indices from before the removal
		CHECK(RefSkeleton.FindRawBoneIndex(TEXT("Spine")) == 1);
		CHECK(RefSkeleton.FindBoneIndex(TEXT("Hand")) == 3);
		REQUIRE(RefSkeleton.GetNum() == 5);
		CHECK(RefSkeleton.GetRefBoneInfo()[4].Name == VirtualBones[0].Name);
		CHECK(RefSkeleton.GetRefBonePose()[4].GetTranslation().Equals(FVector(3.0, 0.0, 0.0), 1.e-4));
	}

	SECTION("Two duplicated names, whose later bones have children")
	{
		TArray<FMeshBoneInfo> Bones;
		Bones.Emplace(TEXT("Root"), TEXT("Root"), INDEX_NONE);
		Bones.Emplace(TEXT("Arm"), TEXT("Arm"), 0);
		Bones.Emplace(TEXT("Leg"), TEXT("Leg"), 0);
		Bones.Emplace(TEXT("Leg"), TEXT("Leg"), 0);
		Bones.Emplace(TEXT("Arm"), TEXT("Arm"), 0);
		Bones.Emplace(TEXT("Hand"), TEXT("Hand"), 4);
		Bones.Emplace(TEXT("Foot"), TEXT("Foot"), 3);
		Bones.Emplace(TEXT("Finger"), TEXT("Finger"), 5);
		TArray<FTransform> Poses;
		Poses.Init(FTransform::Identity, Bones.Num());
		const TMap<FName, int32> NameToIndexMap = { { TEXT("Root"), 0 }, { TEXT("Arm"), 4 }, { TEXT("Leg"), 3 }, { TEXT("Hand"), 5 }, { TEXT("Foot"), 6 }, { TEXT("Finger"), 7 } };
		const TArray<uint8> Bytes = WriteReferenceSkeletonFields(Bones, Poses, NameToIndexMap, /*bWithEditorData*/ false);

		FReferenceSkeleton RefSkeleton;
		FMemoryReader Reader(Bytes);
		Reader.SetFilterEditorOnly(true);
		Reader << RefSkeleton;
		REQUIRE(RefSkeleton.GetRawBoneNum() == 8);

		{
			LOG_SCOPE_VERBOSITY_OVERRIDE(LogSkeletalMesh, ELogVerbosity::NoLogging);
			RefSkeleton.RemoveDuplicateBones(TEXT("TestMesh"), {}, DuplicateBones);
		}

		// Catches: a second removal that uses an index from before the first one, and so removes Hand instead of Arm
		CHECK((DuplicateBones == TArray<FBoneIndexType>{ 3, 3 }));
		REQUIRE((RefSkeleton.GetRawRefBoneNames() == TArray<FName>{ TEXT("Root"), TEXT("Arm"), TEXT("Leg"), TEXT("Hand"), TEXT("Foot"), TEXT("Finger") }));

		// Catches: children of a removed bone that end up below the bone before it, or bones that keep the parent index of
		// their neighbour
		CHECK(RefSkeleton.GetRawParentIndex(1) == 0);
		CHECK(RefSkeleton.GetRawParentIndex(2) == 0);
		CHECK(RefSkeleton.GetRawParentIndex(3) == 1);
		CHECK(RefSkeleton.GetRawParentIndex(4) == 2);
		CHECK(RefSkeleton.GetRawParentIndex(5) == 3);
	}

	SECTION("Nothing changes without duplicates")
	{
		FReferenceSkeleton RefSkeleton;
		{
			FTestReferenceSkeletonModifier Modifier(RefSkeleton);
			AddTestBones(Modifier);
		}
		RefSkeleton.RemoveDuplicateBones(TEXT("TestMesh"), {}, DuplicateBones);

		// Catches: indices from an earlier call left in the result, or a bone removed by mistake
		CHECK(DuplicateBones.IsEmpty());
		CHECK((RefSkeleton.GetRawRefBoneNames() == TArray<FName>{ TEXT("Root"), TEXT("Hip"), TEXT("Foot"), TEXT("Hand") }));
	}
}
#endif // WITH_EDITORONLY_DATA

TEST_CASE("RenderAssets::ReferenceSkeleton::Serialization keeps its format", "[RenderAssets][ReferenceSkeleton]")
{
	const TArray<FDerivedBoneInfo> VirtualBones = { { .Name = TEXT("HipToHand"), .SourceName = TEXT("Hip"), .TargetName = TEXT("Hand") } };
	FReferenceSkeleton Saved;
	{
		FTestReferenceSkeletonModifier Modifier(Saved, VirtualBones);
		AddTestBones(Modifier);
	}

	for (const bool bWithEditorData : { false, true })
	{
#if !WITH_EDITORONLY_DATA
		if (bWithEditorData)
		{
			continue;
		}
#endif
		TArray<uint8> Bytes;
		FMemoryWriter Writer(Bytes);
		Writer.SetFilterEditorOnly(!bWithEditorData);
		Writer << Saved;

		// Catches: a field added, dropped or reordered in saved or cooked meshes and skeletons, or a virtual bone saved
		CHECK(Bytes == WriteReferenceSkeletonFields(Saved.GetRawRefBoneInfo(), Saved.GetRawRefBonePose(), Saved.GetRawNameToIndexMap(), bWithEditorData));

		FReferenceSkeleton Loaded;
		FMemoryReader Reader(Bytes);
		Reader.SetFilterEditorOnly(!bWithEditorData);
		Reader << Loaded;

		// Catches: a load that reads less than was saved, or that leaves the final bones empty until the first rebuild
		CHECK(Reader.Tell() == Bytes.Num());
		REQUIRE(Loaded.GetRawRefBoneNames() == Saved.GetRawRefBoneNames());
		REQUIRE(Loaded.GetNum() == 4);
		REQUIRE(Loaded.GetRefBonePose().Num() == 4);
		CHECK(Loaded.FindBoneIndex(TEXT("Foot")) == 2);
		CHECK(Loaded.GetParentIndex(2) == 1);
		CHECK(Loaded.GetRefBonePose()[2].Equals(Saved.GetRefBonePose()[2]));
#if WITH_EDITORONLY_DATA
		CHECK(Loaded.GetRawRefBoneInfo()[2].ExportName == (bWithEditorData ? TEXT("Foot") : TEXT("")));
#endif
	}

	SECTION("Packages from before the root bone fix load with a root that has no parent")
	{
		TArray<uint8> Bytes;
		FMemoryWriter Writer(Bytes);
		int32 NumBones = 1;
		FName RootName(TEXT("Root"));
		int32 RootParent = 0;
		TArray<FTransform> NoPoses;
		TMap<FName, int32> NameToIndexMap = { { RootName, 0 } };
		Writer << NumBones << RootName << RootParent << NoPoses << NameToIndexMap;

		FReferenceSkeleton Loaded;
		FMemoryReader Reader(Bytes);
		Reader.SetUEVer(FPackageFileVersion::CreateUE4Version(VER_UE4_FIXUP_ROOTBONE_PARENT - 1));
		Reader << Loaded;

		// Catches: an old root that is its own parent, so every walk up the hierarchy never ends
		CHECK(Reader.Tell() == Bytes.Num());
		REQUIRE(Loaded.GetNum() == 1);
		CHECK(Loaded.GetRawRefBoneInfo()[0].ParentIndex == INDEX_NONE);
		CHECK(Loaded.GetRefBoneInfo()[0].ParentIndex == INDEX_NONE);
	}
}

TEST_CASE("RenderAssets::ReferenceSkeleton::Missing parents are added to a bone list", "[RenderAssets][ReferenceSkeleton]")
{
	SECTION("A list gets the parents it lacks and loses the bones that don't exist")
	{
		FReferenceSkeleton RefSkeleton;
		{
			FTestReferenceSkeletonModifier Modifier(RefSkeleton);
			AddTestBones(Modifier);
		}

		// Catches: a pose that evaluates a bone without its parent, or reads past the skeleton's bones
		TArray<FBoneIndexType> BoneIndices = { 9, 3, 2 };
		RefSkeleton.EnsureParentsExistAndSort(BoneIndices);
		CHECK((BoneIndices == TArray<FBoneIndexType>{ 0, 1, 2, 3 }));
	}

	SECTION("A long chain is completed from its last bone")
	{
		// More bones than the function tracks without an allocation
		constexpr int32 NumBones = 1500;
		FReferenceSkeleton RefSkeleton;
		{
			FTestReferenceSkeletonModifier Modifier(RefSkeleton);
			for (int32 BoneIndex = 0; BoneIndex < NumBones; ++BoneIndex)
			{
				Modifier.AddBone(*FString::Printf(TEXT("Bone_%d"), BoneIndex), BoneIndex - 1);
			}
		}

		TArray<FBoneIndexType> BoneIndices = { NumBones - 1 };
		RefSkeleton.EnsureParentsExist(BoneIndices);

		// Catches: bones beyond the first 1024 that are lost or counted twice
		REQUIRE(BoneIndices.Num() == NumBones);
		bool bAllInOrder = true;
		for (int32 BoneIndex = 0; BoneIndex < NumBones; ++BoneIndex)
		{
			bAllInOrder &= BoneIndices[BoneIndex] == BoneIndex;
		}
		CHECK(bAllInOrder);
	}
}

} // namespace UE::RenderAssets::Tests

#endif // WITH_LOW_LEVEL_TESTS
