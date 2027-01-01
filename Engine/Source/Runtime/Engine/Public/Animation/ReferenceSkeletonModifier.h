// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "ReferenceSkeleton.h"

#define UE_API ENGINE_API

class USkeleton;

// Allow modifications to a reference skeleton while guaranteeing that virtual bones remain valid.
struct FReferenceSkeletonModifier : public FReferenceSkeletonModifierBase
{
	// InSkeleton gives the virtual bones, and can be null for a reference skeleton without any
	FReferenceSkeletonModifier(FReferenceSkeleton& InRefSkel, const USkeleton* InSkeleton) : FReferenceSkeletonModifierBase(InRefSkel), Skeleton(InSkeleton) {}
	UE_API FReferenceSkeletonModifier(USkeleton* InSkeleton);
	UE_API ~FReferenceSkeletonModifier();

private:
	const USkeleton* Skeleton;
};

#undef UE_API
