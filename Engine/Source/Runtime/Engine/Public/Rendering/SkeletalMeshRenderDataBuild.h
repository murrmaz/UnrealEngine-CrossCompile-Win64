// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "HAL/Platform.h"
#include "Misc/EnumClassFlags.h"

/** Flags used when building vertex buffers. */
enum class ESkeletalMeshVertexFlags : uint8
{
	None								= 0x0,
	UseFullPrecisionUVs					= 0x1,
	HasVertexColors						= 0x2,
	UseHighPrecisionTangentBasis		= 0x4,
	UseBackwardsCompatibleF16TruncUVs	= 0x8,
	UseHighPrecisionWeights				= 0x10,
};
ENUM_CLASS_FLAGS(ESkeletalMeshVertexFlags);

#if WITH_EDITOR

#include "Animation/SkeletalMeshVertexAttribute.h"
#include "BoneIndices.h"
#include "Containers/ArrayView.h"
#include "GPUSkinPublicDefs.h"
#include "Rendering/SkeletalMeshBoneMap.h"

#define UE_API ENGINE_API

class FSkeletalMeshLODModel;
class FSkeletalMeshLODRenderData;
class FSkeletalMeshRenderData;
class FSkinnedAssetCompilationContext;
class ITargetPlatform;
class USkinnedAsset;

/** Builds skeletal mesh render data from the imported model of an asset. */
namespace UE::SkeletalMeshRenderData
{

struct FLODBuildSettings
{
	FSkelMeshBoneMap UnifiedBoneMap;
	ESkeletalMeshVertexFlags BuildFlags = ESkeletalMeshVertexFlags::None;
	bool bBuildHalfEdgeBuffers = false;

	/**
	 * Sort and normalize skin weights when storing them as 8 bits (see ESkeletalMeshBuildVersion::NormalizedEightBitSkinWeights)
	 * Off by default to preserve the legacy behavior.
	 */
	bool bNormalizeEightBitSkinWeights = false;

	/**
	 * Target platform for per-platform vertex attribute filtering (only set on direct-conversion builds;
	 * when null, falls back to IsEnabledForRender() to preserve legacy behavior).
	 */
	const ITargetPlatform* TargetPlatform = nullptr;
};

/** Fills new, empty render data from derived data, or builds it from the owner's imported model and stores it as derived data. */
UE_API void Cache(FSkeletalMeshRenderData& RenderData, const ITargetPlatform* TargetPlatform, USkinnedAsset* Owner, FSkinnedAssetCompilationContext* ContextPtr);

/**
 * Initialize render data (e.g. vertex buffers) from model info
 *
 * @param VertexAttributeInfos The vertex attributes to possibly include and their stored data type.
 * @param BuildSettings Forwards relevant settings from LodInfo, See ESkeletalMeshVertexFlags.
 */
UE_API void BuildFromLODModel(
	FSkeletalMeshLODRenderData& OutLODRenderData,
	const FSkeletalMeshLODModel& LODModel,
	TConstArrayView<FSkeletalMeshVertexAttributeInfo> VertexAttributeInfos = {},
	const FLODBuildSettings& BuildSettings = FLODBuildSettings());

/**
 * Sorts the influences of a vertex by weight and normalizes the weights as 8-bit values that sum up to exactly 255.
 * The normalized weights are written back mapped to the 16-bit range. Used when bNormalizeEightBitSkinWeights is set.
 * Both views must have the same size, no larger than MAX_TOTAL_INFLUENCES.
 * Like FBoneWeights, only the InMaxInfluences strongest influences are kept, and the others are discarded before normalizing.
 */
UE_API void NormalizeEightBitSkinWeights(TArrayView<FBoneIndexType> InOutInfluenceBones, TArrayView<uint16> InOutInfluenceWeights, int32 InMaxInfluences = MAX_TOTAL_INFLUENCES);

} // namespace UE::SkeletalMeshRenderData

#undef UE_API

#endif // WITH_EDITOR
