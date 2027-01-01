// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "AnimationAssetRuleCases.h"

#include "Animation/AnimationAsset.h"
#include "Animation/BlendSpace.h"
#include "Animation/PoseAsset.h"
#include "Animation/Skeleton.h"
#include "AnimationAsset.catalogue.h"
#include "AnimationValidationTestUserData.h"
#include "Engine/SkeletalMesh.h"
#include "SkeletalMeshEngineData.h"
#include "TestHandles/AnimationAssetTestHandle.h"
#include "TestHandles/SkeletonTestHandle.h"
#include "UObject/Class.h"

namespace UE::AnimationValidation::Tests::AnimationAsset
{
	namespace
	{
		UAnimationAsset* AddParent(FFixtureBase& Fixture, const UClass* Class, const TCHAR* Name, USkeleton* Skeleton)
		{
			UAnimationAsset* Parent = Fixture.Add<UAnimationAsset>(Class, Name).Get();
			Parent->SetSkeleton(Skeleton);
			return Parent;
		}
	}

	const TArray<TRuleCase<FFixtureBase>>& GetRuleCases()
	{
		static const TArray<TRuleCase<FFixtureBase>> Cases = []()
		{
			using namespace UE::AnimationValidation::Rules;

			TArray<TRuleCase<FFixtureBase>> Table;

			// A nullptr skeleton is refused
			RULE_CASE(AnimationAsset_0001, NoSkeleton, [](FFixtureBase& F)
			{
				F.GetAsset<UAnimationAsset>()->SetSkeleton(nullptr);
				return true;
			});
			// A parent stored without its mapping table is refused: the editor dereferences the table when it loads the asset
			RULE_CASE(AnimationAsset_0002, ParentWithoutMappingTable, [](FFixtureBase& F)
			{
				UAnimationAsset* Asset = F.GetAsset<UAnimationAsset>();
				FAnimationAssetHandle(Asset).ParentAsset(AddParent(F, Asset->GetClass(), TEXT("AA_Parent"), Asset->GetSkeleton()), true);
				return true;
			});
			// An empty metadata entry is surfaced as info
			RULE_CASE(AnimationAsset_0003, EmptyMetaData, [](FFixtureBase& F)
			{
				F.GetAsset<UAnimationAsset>()->AddMetaData(nullptr);
				return true;
			});
			// An empty asset user data entry is surfaced as info
			RULE_CASE(AnimationAsset_0004, EmptyUserData, [](FFixtureBase& F)
			{
				FAnimationAssetHandle(F.GetAsset<UAnimationAsset>()).AssetUserData().Add(nullptr);
				return true;
			});
			// Two user data objects of one class are surfaced as a warning
			RULE_CASE(AnimationAsset_0005, DuplicateUserData, [](FFixtureBase& F)
			{
				UAnimationAsset* Asset = F.GetAsset<UAnimationAsset>();
				FAnimationAssetHandle Handle(Asset);
				Handle.AssetUserData().Add(F.AddInside<UAnimationValidationTestUserData>(Asset).Get());
				Handle.AssetUserData().Add(F.AddInside<UAnimationValidationTestUserData>(Asset).Get());
				return true;
			});
			// A parent of another class is surfaced as info; SetParentAsset compares the class with itself and accepts it
			RULE_CASE(AnimationAsset_0101, ParentOfOtherClass, [](FFixtureBase& F)
			{
				UAnimationAsset* Asset = F.GetAsset<UAnimationAsset>();
				const UClass* OtherClass = Asset->IsA<UPoseAsset>() ? UBlendSpace::StaticClass() : UPoseAsset::StaticClass();
				Asset->SetParentAsset(AddParent(F, OtherClass, TEXT("AA_Parent"), Asset->GetSkeleton()));
				return true;
			});
			// A parent on another skeleton is surfaced as info; SetParentAsset refuses it, so a valid parent is replaced behind its back
			RULE_CASE(AnimationAsset_0102, ParentOnOtherSkeleton, [](FFixtureBase& F)
			{
				UAnimationAsset* Asset = F.GetAsset<UAnimationAsset>();
				Asset->SetParentAsset(AddParent(F, Asset->GetClass(), TEXT("AA_Parent"), Asset->GetSkeleton()));
				FSkeletonHandle Other = F.Add<USkeleton>(TEXT("SK_Other")).SingleBone();
				FAnimationAssetHandle(Asset).ParentAsset(AddParent(F, Asset->GetClass(), TEXT("AA_OtherParent"), Other.Get()), true);
				return true;
			});
			// A parent with a parent of its own is surfaced as info; SetParentAsset refuses such a parent, so the parent gets its own parent after the link
			RULE_CASE(AnimationAsset_0103, ParentIsChild, [](FFixtureBase& F)
			{
				UAnimationAsset* Asset = F.GetAsset<UAnimationAsset>();
				UAnimationAsset* Parent = AddParent(F, Asset->GetClass(), TEXT("AA_Parent"), Asset->GetSkeleton());
				Asset->SetParentAsset(Parent);
				Parent->SetParentAsset(AddParent(F, Asset->GetClass(), TEXT("AA_Grandparent"), Asset->GetSkeleton()));
				return true;
			});
			// A preview mesh on an incompatible skeleton is surfaced as info
			RULE_CASE(AnimationAsset_0104, PreviewMeshOnForeignSkeleton, [](FFixtureBase& F)
			{
				FSkeletonHandle Other = F.Add<USkeleton>(TEXT("SK_Other")).SingleBone();
				TTestHandle<USkeletalMesh> Mesh = F.Add<USkeletalMesh>(TEXT("SKM_Other"));
				Mesh->GetPartial<FSkeletalMeshEngineData>().SetSkeleton(Other);
				F.GetAsset<UAnimationAsset>()->SetPreviewMesh(Mesh);
				return true;
			});
			// A preview pose asset on an incompatible skeleton is surfaced as info
			RULE_CASE(AnimationAsset_0105, PreviewPoseAssetOnForeignSkeleton, [](FFixtureBase& F)
			{
				FSkeletonHandle Other = F.Add<USkeleton>(TEXT("SK_Other")).SingleBone();
				TTestHandle<UPoseAsset> PoseAsset = F.Add<UPoseAsset>(TEXT("PA_Other"));
				PoseAsset->SetSkeleton(Other);
				F.GetAsset<UAnimationAsset>()->PreviewPoseAsset = PoseAsset;
				return true;
			});

			return Table;
		}();

		return Cases;
	}
}
