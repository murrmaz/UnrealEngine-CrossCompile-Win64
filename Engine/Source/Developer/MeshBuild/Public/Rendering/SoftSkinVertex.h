// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#if WITH_EDITOR

#include "Containers/ArrayView.h"
#include "GPUSkinPublicDefs.h"
#include "Math/Color.h"
#include "Math/Vector.h"
#include "Math/Vector2D.h"
#include "Math/Vector4.h"
#include "MeshUVChannelInfo.h"

#define UE_API MESHBUILD_API

class FArchive;
class FSkeletalMeshUnifiedBoneIndices;

/** A skinned vertex of an imported skeletal mesh model, at full precision. Render data is built from these. */
struct FSoftSkinVertex
{
	FVector3f			Position;

	// Tangent, U-direction
	FVector3f			TangentX;
	// Binormal, V-direction
	FVector3f			TangentY;
	// Normal
	FVector4f			TangentZ;

	// UVs
	FVector2f		UVs[MAX_TEXCOORDS];
	// VertexColor
	FColor			Color;
	uint16			InfluenceBones[MAX_TOTAL_INFLUENCES];
	uint16			InfluenceWeights[MAX_TOTAL_INFLUENCES];

	/** Returns the maximum weight of any bone that influences this vertex. */
	UE_API uint16 GetMaximumWeight() const;

	/**
	 * Changes the influence bones from indices into a section's bone map to unified bone indices. An influence whose bone
	 * cannot be mapped is logged as an error and cleared.
	 *
	 * @param BoneMap - the bone map of the section this vertex belongs to
	 * @param UnifiedBoneIndices - the unified bones, must be valid
	 */
	UE_API void RemapToUnifiedBones(TConstArrayView<uint16> BoneMap, const FSkeletalMeshUnifiedBoneIndices& UnifiedBoneIndices);

	/**
	* Serializer. Exported for the tests in Engine
	*
	* @param Ar - archive to serialize with
	* @param V - vertex to serialize
	* @return archive that was used
	*/
	friend UE_API FArchive& operator<<(FArchive& Ar, FSoftSkinVertex& V);
};

#undef UE_API

#endif // WITH_EDITOR
