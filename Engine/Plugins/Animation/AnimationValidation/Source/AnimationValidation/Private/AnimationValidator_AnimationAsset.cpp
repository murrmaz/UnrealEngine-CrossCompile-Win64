// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "AnimationValidator_AnimationAsset.h"

#include "AnimationAsset.catalogue.h"
#include "Animation/AnimationAsset.h"
#include "Animation/AnimMetaData.h"
#include "Animation/PoseAsset.h"
#include "Animation/Skeleton.h"
#include "Containers/Map.h"
#include "Engine/AssetUserData.h"
#include "Engine/SkeletalMesh.h"
#include "SkeletalMeshEngineData.h"

#include UE_INLINE_GENERATED_CPP_BY_NAME(AnimationValidator_AnimationAsset)

#define LOCTEXT_NAMESPACE "AnimationValidator_AnimationAsset"

void UAnimationValidator_AnimationAsset::ValidateSkeleton(const UAnimationAsset& Asset, UAnimationValidatorBase& Validator)
{
	using namespace UE::AnimationValidation::Rules;

	if (Asset.GetSkeleton() == nullptr)
	{
		UE::AnimationValidation::Report(Validator, Asset, AnimationAsset_0001, LOCTEXT("NoSkeleton", "the asset has no skeleton; set the skeleton its animation was made for"));
	}
}

void UAnimationValidator_AnimationAsset::ValidateParentAsset(const UAnimationAsset& Asset, UAnimationValidatorBase& Validator)
{
	using namespace UE::AnimationValidation::Rules;

	if (const UAnimationAsset* ParentAsset = Asset.ParentAsset)
	{
		if (Asset.GetAssetMappingTable() == nullptr)
		{
			UE::AnimationValidation::Report(Validator, Asset, AnimationAsset_0002, FText::Format(LOCTEXT("ParentWithoutMappingTable", "parent asset {0} is set without an asset mapping table; set the parent asset again in the editor"), FText::FromName(ParentAsset->GetFName())));
		}
		if (ParentAsset->GetClass() != Asset.GetClass())
		{
			UE::AnimationValidation::Report(Validator, Asset, AnimationAsset_0101, FText::Format(LOCTEXT("ParentOfOtherClass", "parent asset {0} is a {1}, not a {2}; use a parent of the same class"), FText::FromName(ParentAsset->GetFName()), FText::FromName(ParentAsset->GetClass()->GetFName()), FText::FromName(Asset.GetClass()->GetFName())));
		}
		if (ParentAsset->GetSkeleton() != Asset.GetSkeleton())
		{
			UE::AnimationValidation::Report(Validator, Asset, AnimationAsset_0102, FText::Format(LOCTEXT("ParentOnOtherSkeleton", "parent asset {0} uses skeleton {1}, this asset uses {2}; the parent link is dropped on the next load"), FText::FromName(ParentAsset->GetFName()), FText::FromString(GetNameSafe(ParentAsset->GetSkeleton())), FText::FromString(GetNameSafe(Asset.GetSkeleton()))));
		}
		if (ParentAsset->HasParentAsset())
		{
			UE::AnimationValidation::Report(Validator, Asset, AnimationAsset_0103, FText::Format(LOCTEXT("ParentIsChild", "parent asset {0} has a parent of its own; use its top-level parent instead"), FText::FromName(ParentAsset->GetFName())));
		}
	}
}

void UAnimationValidator_AnimationAsset::ValidateMetaData(const UAnimationAsset& Asset, UAnimationValidatorBase& Validator)
{
	using namespace UE::AnimationValidation::Rules;

	const TArray<UAnimMetaData*>& MetaData = Asset.GetMetaData();
	for (int32 Index = 0; Index < MetaData.Num(); ++Index)
	{
		if (MetaData[Index] == nullptr)
		{
			UE::AnimationValidation::Report(Validator, Asset, AnimationAsset_0003, FText::Format(LOCTEXT("EmptyMetaData", "metadata entry {0} is empty; remove it"), FText::AsNumber(Index)));
		}
	}
}

void UAnimationValidator_AnimationAsset::ValidateAssetUserData(const UAnimationAsset& Asset, UAnimationValidatorBase& Validator)
{
	using namespace UE::AnimationValidation::Rules;

	const TArray<UAssetUserData*>* UserDataArray = Asset.GetAssetUserDataArray();
	if (UserDataArray == nullptr)
	{
		return;
	}

	TMap<const UClass*, int32> CountPerClass;
	for (int32 Index = 0; Index < UserDataArray->Num(); ++Index)
	{
		if (const UAssetUserData* UserData = (*UserDataArray)[Index])
		{
			++CountPerClass.FindOrAdd(UserData->GetClass());
		}
		else
		{
			UE::AnimationValidation::Report(Validator, Asset, AnimationAsset_0004, FText::Format(LOCTEXT("EmptyUserData", "asset user data entry {0} is empty; remove it"), FText::AsNumber(Index)));
		}
	}

	for (const TPair<const UClass*, int32>& Pair : CountPerClass)
	{
		if (Pair.Value > 1)
		{
			UE::AnimationValidation::Report(Validator, Asset, AnimationAsset_0005, FText::Format(LOCTEXT("DuplicateUserData", "the asset holds {0} asset user data objects of class {1}; a lookup by class only finds the first, merge or remove the others"), FText::AsNumber(Pair.Value), FText::FromName(Pair.Key->GetFName())));
		}
	}
}

void UAnimationValidator_AnimationAsset::ValidatePreviewAssets(const UAnimationAsset& Asset, UAnimationValidatorBase& Validator)
{
	using namespace UE::AnimationValidation::Rules;

	const USkeleton* Skeleton = Asset.GetSkeleton();
	if (Skeleton == nullptr)
	{
		return;
	}

	if (const USkeletalMesh* PreviewMesh = Asset.GetPreviewMesh())
	{
		const FSkeletalMeshEngineData& EngineData = PreviewMesh->GetPartial<FSkeletalMeshEngineData>();
		const USkeleton* MeshSkeleton = EngineData.GetSkeleton();
		if (MeshSkeleton == nullptr || !MeshSkeleton->IsCompatibleForEditor(Skeleton))
		{
			UE::AnimationValidation::Report(Validator, Asset, AnimationAsset_0104, FText::Format(LOCTEXT("PreviewMeshIncompatible", "preview mesh {0} uses skeleton {1}, which is not compatible with {2}; the editor drops it"), FText::FromName(PreviewMesh->GetFName()), FText::FromString(GetNameSafe(EngineData.GetSkeleton())), FText::FromName(Skeleton->GetFName())));
		}
	}

	if (const UPoseAsset* PreviewPoseAsset = Asset.PreviewPoseAsset)
	{
		const USkeleton* PoseSkeleton = PreviewPoseAsset->GetSkeleton();
		if (PoseSkeleton == nullptr || !Skeleton->IsCompatibleForEditor(PoseSkeleton))
		{
			UE::AnimationValidation::Report(Validator, Asset, AnimationAsset_0105, FText::Format(LOCTEXT("PreviewPoseIncompatible", "preview pose asset {0} uses skeleton {1}, which is not compatible with {2}"), FText::FromName(PreviewPoseAsset->GetFName()), FText::FromString(GetNameSafe(PreviewPoseAsset->GetSkeleton())), FText::FromName(Skeleton->GetFName())));
		}
	}
}

const UClass* UAnimationValidator_AnimationAsset::GetValidatedClass() const
{
	return UAnimationAsset::StaticClass();
}

void UAnimationValidator_AnimationAsset::ValidateAnimationAsset(UObject& InAsset, FDataValidationContext& InContext)
{
	const UAnimationAsset& Asset = *CastChecked<UAnimationAsset>(&InAsset);
	ValidateSkeleton(Asset, *this);
	ValidateParentAsset(Asset, *this);
	ValidateMetaData(Asset, *this);
	ValidateAssetUserData(Asset, *this);
	ValidatePreviewAssets(Asset, *this);
}

#undef LOCTEXT_NAMESPACE
