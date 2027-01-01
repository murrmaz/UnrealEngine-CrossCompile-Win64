// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "ChaosDeformableBase/DeformableAssetBase.h"
#include "SkinnedAssetEngineFunctions.h"

#include "DeformableAssetEngineFunctions.generated.h"

/**
 * Gives code that has a USkinnedAsset the skeleton and the physics assets of a cloth or deformable asset, from the virtual functions of the
 * asset class. These assets have no sockets and no mesh deformers of their own.
 */
UPARTIAL(UChaosDeformableAssetBase)
struct FChaosDeformableAssetEngineFunctions : public FSkinnedAssetEngineFunctions
{
	GENERATED_BODY()

	virtual USkeleton* GetSkeleton() override;
	virtual const USkeleton* GetSkeleton() const override;
	virtual void SetSkeleton(USkeleton* InSkeleton) override;
	virtual UPhysicsAsset* GetPhysicsAsset() const override;
	virtual UPhysicsAsset* GetShadowPhysicsAsset() const override;
};
