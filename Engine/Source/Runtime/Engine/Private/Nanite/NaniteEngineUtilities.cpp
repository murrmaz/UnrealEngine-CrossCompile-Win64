// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Nanite/NaniteEngineUtilities.h"

#include "Engine/SkeletalMesh.h"
#include "SkeletalMeshEngineData.h"

namespace Nanite
{

#if WITH_EDITORONLY_DATA

bool IsFallbackPotentiallyReduced(USkeletalMesh* SkeletalMesh)
{
	const bool bIsNaniteEnabled = SkeletalMesh->IsNaniteEnabled();
	const bool bHasClothing = SkeletalMesh->GetPartial<FSkeletalMeshEngineData>().GetMeshClothingAssets().Num() > 0;
	const bool bHasMorphTargets = SkeletalMesh->GetNumMorphTargets() > 0;
	const bool bIsAssembly = SkeletalMesh->IsNaniteAssembly();

	// A mesh deformed over the vertices of its LOD 0 (morph targets, clothing, and the mesh deformers Support Nanite Deformation is for,
	// whose deltas are indexed by those vertices) can't have that LOD replaced by a reduced fallback
	const bool bIsDeformedByVertex = bHasClothing || bHasMorphTargets || SkeletalMesh->BuildsNaniteDeformationData();
	const bool bFallbackAllowed = bIsAssembly || !bIsDeformedByVertex;
	return bIsNaniteEnabled && bFallbackAllowed && SkeletalMesh->NaniteSettings.IsFallbackPotentiallyReduced();
}

#endif

}

