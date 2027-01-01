// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "SkinnedAssetEngineFunctions.h"

#include "SkeletalMeshEngineData.h"

#include UE_INLINE_GENERATED_CPP_BY_NAME(SkinnedAssetEngineFunctions)

FSkinnedAssetEngineFunctions::~FSkinnedAssetEngineFunctions() = default;

USkeleton* FSkinnedAssetEngineFunctions::GetSkeleton()
{
	return nullptr;
}

const USkeleton* FSkinnedAssetEngineFunctions::GetSkeleton() const
{
	return nullptr;
}

void FSkinnedAssetEngineFunctions::SetSkeleton(USkeleton* InSkeleton)
{
}

UPhysicsAsset* FSkinnedAssetEngineFunctions::GetPhysicsAsset() const
{
	return nullptr;
}

UPhysicsAsset* FSkinnedAssetEngineFunctions::GetShadowPhysicsAsset() const
{
	return nullptr;
}

TArray<USkeletalMeshSocket*> FSkinnedAssetEngineFunctions::GetActiveSocketList() const
{
	return {};
}

USkeletalMeshSocket* FSkinnedAssetEngineFunctions::FindSocket(FName InSocketName) const
{
	return nullptr;
}

USkeletalMeshSocket* FSkinnedAssetEngineFunctions::FindSocketInfo(FName InSocketName, FTransform& OutTransform, int32& OutBoneIndex, int32& OutIndex) const
{
	OutTransform = FTransform::Identity;
	OutBoneIndex = INDEX_NONE;
	OutIndex = INDEX_NONE;
	return nullptr;
}

UMeshDeformer* FSkinnedAssetEngineFunctions::GetDefaultMeshDeformer() const
{
	return nullptr;
}

UMeshDeformerCollection* FSkinnedAssetEngineFunctions::GetTargetMeshDeformers() const
{
	return nullptr;
}

USkeleton* FSkeletalMeshEngineFunctions::GetSkeleton()
{
	return GetOwner().GetPartial<FSkeletalMeshEngineData>().GetSkeleton();
}

const USkeleton* FSkeletalMeshEngineFunctions::GetSkeleton() const
{
	return GetOwner().GetPartial<FSkeletalMeshEngineData>().GetSkeleton();
}

void FSkeletalMeshEngineFunctions::SetSkeleton(USkeleton* InSkeleton)
{
	GetOwner().GetPartial<FSkeletalMeshEngineData>().SetSkeleton(InSkeleton);
}

UPhysicsAsset* FSkeletalMeshEngineFunctions::GetPhysicsAsset() const
{
	return GetOwner().GetPartial<FSkeletalMeshEngineData>().GetPhysicsAsset();
}

UPhysicsAsset* FSkeletalMeshEngineFunctions::GetShadowPhysicsAsset() const
{
	return GetOwner().GetPartial<FSkeletalMeshEngineData>().GetShadowPhysicsAsset();
}

TArray<USkeletalMeshSocket*> FSkeletalMeshEngineFunctions::GetActiveSocketList() const
{
	return GetOwner().GetPartial<FSkeletalMeshEngineData>().GetActiveSocketList();
}

USkeletalMeshSocket* FSkeletalMeshEngineFunctions::FindSocket(FName InSocketName) const
{
	return GetOwner().GetPartial<FSkeletalMeshEngineData>().FindSocket(InSocketName);
}

USkeletalMeshSocket* FSkeletalMeshEngineFunctions::FindSocketInfo(FName InSocketName, FTransform& OutTransform, int32& OutBoneIndex, int32& OutIndex) const
{
	return GetOwner().GetPartial<FSkeletalMeshEngineData>().FindSocketInfo(InSocketName, OutTransform, OutBoneIndex, OutIndex);
}

UMeshDeformer* FSkeletalMeshEngineFunctions::GetDefaultMeshDeformer() const
{
	return GetOwner().GetPartial<FSkeletalMeshEngineData>().GetDefaultMeshDeformer();
}

UMeshDeformerCollection* FSkeletalMeshEngineFunctions::GetTargetMeshDeformers() const
{
	return GetOwner().GetPartial<FSkeletalMeshEngineData>().GetTargetMeshDeformers();
}
