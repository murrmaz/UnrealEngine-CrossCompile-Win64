// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "ComponentReregisterContext.h"
#include "Containers/Array.h"
#include "Containers/ArrayView.h"
#include "Containers/IndirectArray.h"
#include "CoreTypes.h"
#include "Templates/Tuple.h"
#include "Templates/UniquePtr.h"
#include "UObject/WeakObjectPtrTemplates.h"

#define UE_API ENGINE_API

class ISkinnedMeshComponent;
class USkeletalMesh;
class USkinnedAsset;

/** Used to recreate all skinned mesh components for a given skinned asset. */
class FSkinnedMeshComponentRecreateRenderStateContext
{
public:

	/** Initialization constructor. */
	UE_API FSkinnedMeshComponentRecreateRenderStateContext(USkinnedAsset* InSkinnedAsset, bool InRefreshBounds = false);

	/** Constructor for a batch of skinned assets. */
	UE_API FSkinnedMeshComponentRecreateRenderStateContext(TArrayView<USkinnedAsset*> InSkinnedAssets, bool InRefreshBounds = false);

	/** Destructor: recreates render state for all components that had their render states destroyed in the constructor. */
	UE_API ~FSkinnedMeshComponentRecreateRenderStateContext();

	/** Gets the number of components gathered from the constructor. */
	int32 NumComponents() const { return SkinnedMeshComponents.Num(); }

private:

	/** List of components to reset */
	TArray<TPair<TWeakObjectPtr<>, ISkinnedMeshComponent*>> SkinnedMeshComponents;

	/** Whether we'll refresh the component bounds as we reset */
	bool bRefreshBounds;
};

#if WITH_EDITOR

//Helper to scope skeletal mesh post edit change.
class FScopedSkeletalMeshPostEditChange
{
public:
	/*
	 * This constructor increments the skeletal mesh PostEditChangeStackCounter. If the stack counter is zero before the increment,
	 * the skeletal mesh components are unregistered from the world and release their rendering resources.
	 * @param InbCallPostEditChange - if we are the first scope PostEditChange will be called.
	 * @param InbReregisterComponents - if we are the first scope we will re register component from world and also component render data.
	 */
	UE_API FScopedSkeletalMeshPostEditChange(USkeletalMesh* InSkeletalMesh, bool InbCallPostEditChange = true, bool InbReregisterComponents = true);

	/*
	 * This destructor decrements the skeletal mesh PostEditChangeStackCounter. If the stack counter is zero after the decrement,
	 * the skeletal mesh PostEditChange is called. The components are also registered to the world and their rendering resources are rebuilt.
	 */
	UE_API ~FScopedSkeletalMeshPostEditChange();

	UE_API void SetSkeletalMesh(USkeletalMesh* InSkeletalMesh);

private:
	USkeletalMesh* SkeletalMesh;
	bool bReregisterComponents;
	bool bCallPostEditChange;
	TUniquePtr<FSkinnedMeshComponentRecreateRenderStateContext> RecreateExistingRenderStateContext;
	TIndirectArray<FComponentReregisterContext> ComponentReregisterContexts;
};

//Helper to scope the component register context.
class FScopedSkeletalMeshReregisterContexts
{
public:
	/*
	 * This constructor unregisters all components that use the skeletal mesh from the world. The components also release their rendering resources.
	 */
	UE_API FScopedSkeletalMeshReregisterContexts(USkeletalMesh* InSkeletalMesh);

	/*
	 * This destructor registers all unregistered components to the world again and their rendering resources are rebuilt.
	 */
	UE_API ~FScopedSkeletalMeshReregisterContexts();

private:
	USkeletalMesh* SkeletalMesh;
	TUniquePtr<FSkinnedMeshComponentRecreateRenderStateContext> RecreateExistingRenderStateContext;
	TIndirectArray<FComponentReregisterContext> ComponentReregisterContexts;
};

#endif

#undef UE_API
