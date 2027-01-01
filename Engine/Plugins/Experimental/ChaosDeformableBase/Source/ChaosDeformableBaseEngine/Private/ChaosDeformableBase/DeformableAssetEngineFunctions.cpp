// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "ChaosDeformableBase/DeformableAssetEngineFunctions.h"

#include UE_INLINE_GENERATED_CPP_BY_NAME(DeformableAssetEngineFunctions)

USkeleton* FChaosDeformableAssetEngineFunctions::GetSkeleton()
{
	return GetOwner().GetSkeleton();
}

const USkeleton* FChaosDeformableAssetEngineFunctions::GetSkeleton() const
{
	return GetOwner().GetSkeleton();
}

void FChaosDeformableAssetEngineFunctions::SetSkeleton(USkeleton* InSkeleton)
{
	GetOwner().SetSkeleton(InSkeleton);
}

UPhysicsAsset* FChaosDeformableAssetEngineFunctions::GetPhysicsAsset() const
{
	return GetOwner().GetPhysicsAsset();
}

UPhysicsAsset* FChaosDeformableAssetEngineFunctions::GetShadowPhysicsAsset() const
{
	return GetOwner().GetShadowPhysicsAsset();
}
