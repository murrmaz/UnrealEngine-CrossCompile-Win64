// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreMinimal.h"
#include "MeshBuild.h"
#include "MeshTypes.h"

#define UE_API MESHBUILD_API

class FSkeletalMeshLODModel;
struct FOverlappingCorners;
struct FMeshDescription;
struct FSkeletalMeshOptimizationSettings;

/** How skin weights are carried onto a reduced skeletal mesh description. */
enum class ESkeletalMeshReductionInfluenceTransfer : uint8
{
	/**
	* Each vertex takes the skin weights of the nearest of the source vertices that were collapsed into it.
	* Keeps rigidly bound parts rigid, which suits hard surface models.
	*/
	NearestVertex,

	/**
	* Each vertex takes a blend of the skin weights of the source vertices that were collapsed into it.
	* Keeps weight gradients smooth, which suits organic models.
	*/
	Interpolated,
};

/**
* Inputs to IMeshReduction::ReduceSkeletalMeshDescription, beyond the reduction settings themselves.
* The array views are not copied and only have to stay valid for the duration of the call.
*/
struct FSkeletalMeshDescriptionReductionParams
{
	/**
	* How skin weights, of the default and every other skin weight profile, are carried onto the reduced mesh.
	* The reduced geometry is the same either way. Morph targets are always interpolated.
	*/
	ESkeletalMeshReductionInfluenceTransfer InfluenceTransfer = ESkeletalMeshReductionInfluenceTransfer::NearestVertex;

	/**
	* Optional pose to bake into the reduced mesh, as one matrix per bone of the mesh, relative to the reference pose.
	* Leave empty to reduce the mesh in its reference pose. Normally only the bones in BonesToRemove are posed, since
	* the pose of a bone that stays is applied again by skinning.
	*/
	TConstArrayView<FMatrix> BakePoseBoneTransforms;

	/** Vertices mainly weighted to these bones are made more costly to collapse, by WeightOfPrioritization. */
	TConstArrayView<FName> BonesToPrioritize;

	/** Vertices of these polygon groups are made more costly to collapse, by WeightOfPrioritization. */
	TConstArrayView<FPolygonGroupID> PolygonGroupsToPrioritize;

	/** How much more costly the prioritized vertices are to collapse. */
	float WeightOfPrioritization = 1.0f;

	/** Polygon groups to leave out of the reduced mesh entirely. */
	TConstArrayView<FPolygonGroupID> PolygonGroupsToExclude;

	/**
	* UV channels whose UVs are copied from the nearest source vertex instead of being interpolated between the source
	* vertices that were collapsed into a vertex. Meant for channels that hold data rather than texture coordinates.
	* Every other channel is interpolated.
	*/
	TConstArrayView<int32> NearestVertexUVChannels;

	/** Bones to unbind the reduced mesh from, along with their children. Their weights move to the closest remaining parent. The bones themselves are kept. */
	TConstArrayView<FName> BonesToRemove;

	/**
	* How close the normals, tangents and UVs of two vertex instances of a vertex have to be for them to count as one vertex.
	* Give the thresholds the mesh is built for rendering with, so that the vertex limits of the reduction settings are in
	* terms of the vertices that the built mesh has.
	*/
	FOverlappingThresholds OverlappingThresholds;

	/**
	* When set, a mesh that has vertex instances with invalid normals or tangents is reduced with normals and tangents computed
	* for it, as far as they are invalid. Clear it for a mesh whose normals and tangents are already the ones it is built with,
	* which can leave the corners of degenerate triangles without any, so that the reduction goes by those instead.
	*/
	bool bRepairInvalidNormalsAndTangents = true;

	/**
	* When set, a mesh that the reduction settings ask for no fewer vertices or triangles of than it has is left alone:
	* nothing else is done to it either, and the result says that its geometry was not reduced. Otherwise such a mesh
	* still has its bones removed, its pose baked and its polygon groups left out.
	*/
	bool bRequireActiveReduction = false;

	/** Name of the mesh, only used when reporting problems with it. */
	FString MeshName;
};

/** What IMeshReduction::ReduceSkeletalMeshDescription made of a mesh. */
struct FSkeletalMeshDescriptionReductionResult
{
	/** The vertices the mesh had before it was reduced, counted as the vertex limits of the reduction settings count them. */
	uint32 NumSourceVertices = 0;

	/** The triangles the mesh had before it was reduced, without those of the polygon groups that were left out. */
	uint32 NumSourceTriangles = 0;

	/** False when the reduction settings asked for no fewer vertices or triangles than the mesh had. */
	bool bGeometryWasReduced = false;
};

/**
* Mesh reduction interface.
*/
class IMeshReduction
{
public:
	virtual ~IMeshReduction() = default;

	/**
	* Reduces the raw mesh using the provided reduction settings.
	* @param OutReducedMesh - Upon return contains the reduced mesh.
	* @param OutMaxDeviation - Upon return contains the maximum distance by which the reduced mesh deviates from the original.
	* @param InMesh - The mesh to reduce.
	* @param ReductionSettings - Setting with which to reduce the mesh.
	*/
	virtual void ReduceMeshDescription(
		FMeshDescription& OutReducedMesh,
		float& OutMaxDeviation,
		const FMeshDescription& InMesh,
		const FOverlappingCorners& InOverlappingCorners,
		const struct FMeshReductionSettings& ReductionSettings
	) = 0;

	/**
	* Reduces the provided skeletal mesh.
	* @param OnLODModelReplaced - Optional. Called with the LOD model that the reduced one replaces, on the calling thread. It then owns
	*                             that model and has to delete it. Without it, the reduction deletes the model on the game thread.
	* @returns true if reduction was successful.
	*/
	virtual bool ReduceSkeletalMesh(
		class USkeletalMesh* SkeletalMesh,
		int32 LODIndex,
		const class ITargetPlatform* TargetPlatform,
		const TFunction<void(FSkeletalMeshLODModel*)>& OnLODModelReplaced = {}
	) = 0;

	/**
	* Reduces a skeletal mesh description, as described by FSkeletalMeshAttributes, without going through a USkeletalMesh.
	* Skin weight profiles, morph targets and other attributes of the source are carried onto the reduced mesh.
	* @param OutReducedMesh - Upon success contains the reduced mesh, otherwise left unchanged. Can be the same object as InMesh.
	* @param InMesh - The mesh to reduce. Must have skin weights.
	* @param ReductionSettings - Settings with which to reduce the mesh.
	* @param Params - The remaining inputs to the reduction.
	* @param OutResult - Optional. Upon success describes what was done to the mesh.
	* @returns true if reduction was successful. Reducers without support for this return false.
	*/
	virtual bool ReduceSkeletalMeshDescription(
		FMeshDescription& OutReducedMesh,
		const FMeshDescription& InMesh,
		const FSkeletalMeshOptimizationSettings& ReductionSettings,
		const FSkeletalMeshDescriptionReductionParams& Params,
		FSkeletalMeshDescriptionReductionResult* OutResult = nullptr
		) const
	{
		return false;
	}

	/**
	* Returns a unique string identifying both the reduction plugin itself and the version of the plugin.
	*/
	virtual const FString& GetVersionString() const = 0;

	/**
	*	Returns true if mesh reduction is supported
	*/
	virtual bool IsSupported() const = 0;

	/**
	*	Returns true if mesh reduction is active. Active mean there will be a reduction of the vertices or triangle number
	*/
	virtual bool IsReductionActive(const struct FMeshReductionSettings &ReductionSettings) const = 0;
	virtual bool IsReductionActive(const struct FMeshReductionSettings& ReductionSettings, uint32 NumVertices, uint32 NumTriangles) const = 0;

	virtual bool IsReductionActive(const struct FSkeletalMeshOptimizationSettings &ReductionSettings) const = 0;
	virtual bool IsReductionActive(const struct FSkeletalMeshOptimizationSettings &ReductionSettings, uint32 NumVertices, uint32 NumTriangles) const = 0;
};

namespace UE::MeshBuild
{
	/**
	* Returns the static mesh reduction that the MeshReductionInterface module selected, loading that module if it is not
	* loaded yet. Returns null when no reduction is available, including when the module is not part of the program,
	* which makes static mesh reduction inactive. Asserts when the module is part of the program but fails to load.
	*/
	UE_API IMeshReduction* FindStaticMeshReduction();
}

#undef UE_API
