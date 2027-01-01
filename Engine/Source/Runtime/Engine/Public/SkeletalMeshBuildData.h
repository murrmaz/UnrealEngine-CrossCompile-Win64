// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Engine/SkeletalMesh.h"

#include "SkeletalMeshBuildData.generated.h"

#define UE_API ENGINE_API

#if WITH_EDITOR

struct FMeshDescription;
struct FMorphTargetLODModel;

/**
 * The functions that edit what a skeletal mesh is built from: its source mesh descriptions and its imported model.
 * Code calls them as Mesh->GetPartial<FSkeletalMeshBuildData>().X().
 */
UPARTIAL(USkeletalMesh)
struct FSkeletalMeshBuildData
{
	GENERATED_BODY()

	// Morph targets

	/**
	 * Removes the morph targets with the specified names from all LODs, in one transaction.
	 * @param bInRebuildRenderMesh True to build the render mesh again. Otherwise only its morph targets are updated.
	 * @return true if the mesh had at least one of them.
	 */
	UE_API bool RemoveMorphTargets(TConstArrayView<FName> InMorphTargetNames, bool bInRebuildRenderMesh = false);

	/**
	 * Removes a morph target from all LODs.
	 * @param bInRebuildRenderMesh True to build the render mesh again. Otherwise only its morph targets are updated.
	 * @return true if the mesh had the morph target.
	 */
	UFUNCTION(BlueprintCallable, Category = Mesh, meta = (DevelopmentOnly))
	bool RemoveMorphTarget(const FName InMorphTargetName, bool bInRebuildRenderMesh = false);

	/** Renames a morph target in all LODs. Returns false if it doesn't exist, or if the new name is invalid or in use. */
	UFUNCTION(BlueprintCallable, Category = Mesh, meta = (DevelopmentOnly))
	UE_API bool RenameMorphTarget(FName InOldName, FName InNewName);

	/**
	 * Adds the morph targets of the imported model's LODs to the mesh's list of names. Names that are already in the list keep their order.
	 * @param bInKeepExistingNames False to also remove the names that neither an LOD nor a source model has.
	 */
	UE_API void RebuildMorphTargetNamesFromLODModels(bool bInKeepExistingNames = false);

	/**
	 * Replaces the morph targets of one LOD of the imported model, and updates the mesh's list of names. The render data isn't updated.
	 * Mesh descriptions don't change, so callers that want the edit to survive a full rebuild must also commit it to the mesh description.
	 */
	UE_API void SetMorphTargetsForLOD(int32 LODIndex, TMap<FName, FMorphTargetLODModel>&& InMorphTargets);

	// Skin weight profiles

	/**
	 * Removes the skin weight profiles with the specified names from the mesh descriptions of all LODs, in one transaction.
	 * @param bInRebuildRenderMesh True to build the render mesh again, which is needed for the change to be visible.
	 * @return true if a mesh description had at least one of them.
	 */
	UE_API bool RemoveSkinWeightProfiles(TConstArrayView<FName> InProfileNames, bool bInRebuildRenderMesh = false);

	/**
	 * Removes a skin weight profile from the mesh descriptions of all LODs.
	 * @param bInRebuildRenderMesh True to build the render mesh again, which is needed for the change to be visible.
	 * @return true if a mesh description had the profile.
	 */
	UFUNCTION(BlueprintCallable, Category = Mesh, meta = (DevelopmentOnly))
	bool RemoveSkinWeightProfile(const FName InProfileName, bool bInRebuildRenderMesh = false);

	/**
	 * Renames a skin weight profile in the mesh's list of profiles, and in the imported model and mesh description of each LOD.
	 * Components that use the old name aren't updated. Callers that care must handle them. Call it on the game thread only.
	 *
	 * @param InOldName             An existing user-defined profile name.
	 * @param InNewName             New name. Must not already be in use.
	 * @param bInRebuildRenderMesh  True to build the render mesh again, which is needed for the change to be visible.
	 * @return false on invalid names, missing InOldName, or already in use InNewName.
	 */
	UE_API bool RenameSkinWeightProfile(FName InOldName, FName InNewName, bool bInRebuildRenderMesh = false);

	// Sections and LODs

	/** Disables a section of an LOD and builds the mesh again. Does nothing if clothing is bound to the section. */
	UE_API void RemoveMeshSection(int32 InLodIndex, int32 InSectionIndex);

	/** Replaces material indices that aren't valid, in the sections and the LODMaterialMap of all LODs. */
	UE_API void ValidateAllLodMaterialIndexes();

	/** Raises GenerateUpToLodIndex of sections that have it set to an LOD before their own. */
	UE_API void UpdateGenerateUpToData();

	/** Adds bones to those that the reduction of an LOD removes. */
	UE_API void AddBoneToReductionSetting(int32 LODIndex, const TArray<FName>& BoneNames);
	UE_API void AddBoneToReductionSetting(int32 LODIndex, FName BoneName);

	/**
	 * Clothing used to need a copy of its section with the original one hidden. This removes the copies of meshes that were saved that
	 * way and binds the clothing to the original sections. Call it in the post load only: it reads the version the mesh was saved with.
	 */
	void RemoveLegacyClothingSections();

	/**
	 * Returns the vertex colors of an LOD of the imported model by position.
	 * For matching to reimported meshes that may have changed or copying vertex paint data from mesh to mesh.
	 */
	UE_API TMap<FVector3f, FColor> GetVertexColorData(uint32 PaintingMeshLODIndex = 0) const;

	/** Makes a mesh description from an LOD of the imported model, for LODs that don't have one of their own. The model must have the LOD. */
	UE_API void GetMeshDescriptionFromLODModel(int32 LODIndex, FMeshDescription& OutMeshDescription) const;
};

#endif // WITH_EDITOR

#undef UE_API
