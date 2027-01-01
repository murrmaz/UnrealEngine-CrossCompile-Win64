// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/Array.h"
#include "Engine/SkeletalMesh.h"
#include "Engine/SkinnedAsset.h"
#include "UObject/NameTypes.h"
#include "UObject/ObjectMacros.h"

#include "SkinnedAssetEngineFunctions.generated.h"

#define UE_API ENGINE_API

class UMeshDeformer;
class UMeshDeformerCollection;
class UPhysicsAsset;
class USkeletalMeshSocket;
class USkeleton;

/**
 * The Engine objects of a skinned asset, for code that has a USkinnedAsset and not its type: the skeleton, the physics assets, the sockets
 * and the mesh deformers. An asset type that has them overrides these functions in a partial of its class that derives from this one,
 * which is constructed in place of this one. The functions here are for the types that have none.
 *
 * Code that has a USkeletalMesh uses FSkeletalMeshEngineData, which has the data and needs no virtual call.
 */
UPARTIAL(USkinnedAsset)
struct FSkinnedAssetEngineFunctions
{
	GENERATED_BODY()

	UE_API virtual ~FSkinnedAssetEngineFunctions();

	UE_API virtual USkeleton* GetSkeleton();
	UE_API virtual const USkeleton* GetSkeleton() const;
	UE_API virtual void SetSkeleton(USkeleton* InSkeleton);

	/** The physics asset for collision, ragdoll and bounds. */
	UE_API virtual UPhysicsAsset* GetPhysicsAsset() const;

	/** The physics asset whose shapes capsule shadows use. */
	UE_API virtual UPhysicsAsset* GetShadowPhysicsAsset() const;

	/** The sockets of the asset, and those of its skeleton that it doesn't have a socket of the same name for. */
	UE_API virtual TArray<USkeletalMeshSocket*> GetActiveSocketList() const;

	/** The first socket with the name, of the asset or else of its skeleton. Null for NAME_None. */
	UFUNCTION(BlueprintCallable, Category = "Animation")
	UE_API virtual USkeletalMeshSocket* FindSocket(FName InSocketName) const;

	/**
	 * FindSocket that also returns the socket's local transform, the index of its bone in the asset's reference skeleton and its index
	 * among the sockets of the asset followed by those of the skeleton. They are the identity and INDEX_NONE without a socket.
	 */
	UFUNCTION(BlueprintCallable, Category = "Animation")
	UE_API virtual USkeletalMeshSocket* FindSocketInfo(FName InSocketName, FTransform& OutTransform, int32& OutBoneIndex, int32& OutIndex) const;

	/** The deformer that components use unless they have their own. */
	UE_API virtual UMeshDeformer* GetDefaultMeshDeformer() const;

	/** More deformers that components may use at runtime, so that the cook adds the data they need. */
	UE_API virtual UMeshDeformerCollection* GetTargetMeshDeformers() const;
};

/** Gives skeletal meshes the functions above, from their FSkeletalMeshEngineData. */
UPARTIAL(USkeletalMesh)
struct FSkeletalMeshEngineFunctions : public FSkinnedAssetEngineFunctions
{
	GENERATED_BODY()

	virtual USkeleton* GetSkeleton() override;
	virtual const USkeleton* GetSkeleton() const override;
	virtual void SetSkeleton(USkeleton* InSkeleton) override;
	virtual UPhysicsAsset* GetPhysicsAsset() const override;
	virtual UPhysicsAsset* GetShadowPhysicsAsset() const override;
	virtual TArray<USkeletalMeshSocket*> GetActiveSocketList() const override;
	virtual USkeletalMeshSocket* FindSocket(FName InSocketName) const override;
	virtual USkeletalMeshSocket* FindSocketInfo(FName InSocketName, FTransform& OutTransform, int32& OutBoneIndex, int32& OutIndex) const override;
	virtual UMeshDeformer* GetDefaultMeshDeformer() const override;
	virtual UMeshDeformerCollection* GetTargetMeshDeformers() const override;
};

#undef UE_API
