// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#define USE_COMPRESSED_BONE_TRANSFORM 0

#define GPUSKIN_TRANSFORM_STORAGE_BONE_MAP 0
#define GPUSKIN_TRANSFORM_STORAGE_DIRECT   1

#define SKINNING_DYNAMIC_MESH_BOUNDS_NUM_ELEMENTS_PER_SLOT	2u
#define SKINNING_NO_DYNAMIC_MESH_BOUNDS						0xFFFFFFFFu
#define SKINNING_DYNAMIC_MESH_BOUNDS_INDEX_FLAG				(1u << 30)

#ifdef __cplusplus
#define SKINNING_STATIC_ASSERT(bCondition, Message) static_assert(bCondition, Message)
#else
#define SKINNING_STATIC_ASSERT(bCondition, Message)
#endif

#if defined(__cplusplus) || COMPILER_SUPPORTS_HLSL2021

#ifdef __cplusplus

#include "HLSLTypeAliases.h"

namespace UE::HLSL
{
#endif

struct FAnimBankBlockHeader
{
	float Time;
	uint BoneMapOffset;
	uint SequenceTransformIndex;
	uint MappingTransformIndex;
	uint OutputTransformIndex;
	uint FrameCount;
	uint BoneCount                      : 16;
	uint OutputTransformCopyIndexOffset : 16;
	uint BlockLocalIndex                : 16;
	uint BlockTransformCount            : 16;
};

struct FResolveAttachmentBlockHeader
{
	uint ParentTransformBufferOffset;
	uint ParentMaxTransformCountAndBoneIndex;       // bits [15:0] = MaxTransformCount, [31:16] = BoneIndex
	uint ParentCurrentTransformSlotAndInstanceId;   // bits [7:0] = CurrentTransformSlot, [31:8] = ParentInstanceId
	uint ChildInstanceId;
	uint ChildPrimitiveId;
	float LocalOffsetTranslation[3];
	float LocalOffsetRotation[4];
	float BoneRefPoseRow0[4];
	float BoneRefPoseRow1[4];
	float BoneRefPoseRow2[4];
};
SKINNING_STATIC_ASSERT(sizeof(FResolveAttachmentBlockHeader) == 96, "FResolveAttachmentBlockHeader must be 96 bytes");

// Sentinel stored in the 24-bit ParentInstanceId field meaning "the parent instance was removed".
// ResolveAttachments parks such a child at the origin instead of leaving its GPU transform frozen at the
// removed parent's last value (which looks like the child is floating). 0xFFFFFF is the max representable
// 24-bit id and is reserved as the invalid marker.
#define RESOLVE_ATTACHMENT_INVALID_PARENT_ID 0xFFFFFF

#ifdef __cplusplus
inline void SetMaxTransformCountAndBoneIndex(FResolveAttachmentBlockHeader& H, uint32 MaxTransformCount, uint32 BoneIndex) { H.ParentMaxTransformCountAndBoneIndex = (MaxTransformCount & 0xFFFF) | (BoneIndex << 16); }
inline void SetCurrentTransformSlotAndInstanceId(FResolveAttachmentBlockHeader& H, uint32 CurrentTransformSlot, uint32 ParentInstanceId) { H.ParentCurrentTransformSlotAndInstanceId = (CurrentTransformSlot & 0xFF) | (ParentInstanceId << 8); }
inline uint32 GetMaxTransformCount(const FResolveAttachmentBlockHeader& H)    { return H.ParentMaxTransformCountAndBoneIndex & 0xFFFF; }
inline uint32 GetBoneIndex(const FResolveAttachmentBlockHeader& H)            { return H.ParentMaxTransformCountAndBoneIndex >> 16; }
inline uint32 GetCurrentTransformSlot(const FResolveAttachmentBlockHeader& H) { return H.ParentCurrentTransformSlotAndInstanceId & 0xFF; }
inline uint32 GetParentInstanceId(const FResolveAttachmentBlockHeader& H)     { return H.ParentCurrentTransformSlotAndInstanceId >> 8; }
#else
uint GetMaxTransformCount(FResolveAttachmentBlockHeader H)    { return H.ParentMaxTransformCountAndBoneIndex & 0xFFFF; }
uint GetBoneIndex(FResolveAttachmentBlockHeader H)            { return H.ParentMaxTransformCountAndBoneIndex >> 16; }
uint GetCurrentTransformSlot(FResolveAttachmentBlockHeader H) { return H.ParentCurrentTransformSlotAndInstanceId & 0xFF; }
uint GetParentInstanceId(FResolveAttachmentBlockHeader H)     { return H.ParentCurrentTransformSlotAndInstanceId >> 8; }
#endif

#define ANIM_BANK_FLAG_NONE			0x0
#define ANIM_BANK_FLAG_LOOPING		0x1
#define ANIM_BANK_FLAG_AUTOSTART	0x2

#ifdef __cplusplus
} // namespace UE::HLSL
#endif

#if defined(__cplusplus)
#define UINT_TYPE unsigned int
#else
#define UINT_TYPE uint
#endif

// Animation is always sampled at 30hz
#define ANIM_BANK_SAMPLE_RATE 30.0f

#define SKINNING_BUFFER_HIERARCHY_OFFSET_BITS		22
#define SKINNING_BUFFER_HIERARCHY_OFFSET_INVALID	((1u << SKINNING_BUFFER_HIERARCHY_OFFSET_BITS) - 1u)
#define SKINNING_BUFFER_HIERARCHY_OFFSET_MAX		SKINNING_BUFFER_HIERARCHY_OFFSET_INVALID - 1

#define SKINNING_BUFFER_TRANSFORM_OFFSET_BITS		22
#define SKINNING_BUFFER_TRANSFORM_OFFSET_INVALID	((1u << SKINNING_BUFFER_TRANSFORM_OFFSET_BITS) - 1u)
#define SKINNING_BUFFER_TRANSFORM_OFFSET_MAX		SKINNING_BUFFER_TRANSFORM_OFFSET_INVALID - 1

#define SKINNING_BUFFER_OBJECT_SPACE_OFFSET_BITS	22
#define SKINNING_BUFFER_OBJECT_SPACE_OFFSET_INVALID	((1u << SKINNING_BUFFER_OBJECT_SPACE_OFFSET_BITS) - 1u)
#define SKINNING_BUFFER_OBJECT_SPACE_OFFSET_MAX		SKINNING_BUFFER_OBJECT_SPACE_OFFSET_INVALID - 1

#define SKINNING_BUFFER_INFLUENCE_BITS 5
#define SKINNING_BUFFER_INFLUENCE_MAX (1 << SKINNING_BUFFER_INFLUENCE_BITS)

// Nanite cloth record in the deformation input storage (Scene.Skinning.DeformationInputs), one per primitive with a cloth pose.
// The simulation meshes of all clothing assets share one triangle index space, the Nanite cloth build's (the assets' finest simulation
// meshes concatenated in clothing asset order), and one pose:
//   BlendWeight : float | PoseOffset | PreviousPoseOffset | IndexOffset | RestPoseOffset | PoseFrameNumber | 1 reserved dword | OffsetScale : float
//   BoundsMin : float3, reserved | BoundsMax : float3, reserved (simulated positions in local space, of the assets with a pose)
//   AssetMask : uint4 (bit N: clothing asset N has a pose; the others render skinned)
// Byte offsets; PoseOffset is NANITE_CLOTH_NO_POSE when cloth clusters render skinned. OffsetScale: the largest scale the offset directions
// apply to the cloth data's offsets, for bounds.
// Poses are 6 floats per simulated vertex in local space: position, then the offset direction (the simulation normal scaled by the world
// scale and transformed to local space, not normalized). Rest poses are 6 floats per simulated vertex in simulation space: position, normal.
// Indices are 3 uints per simulated triangle: vertex index : 24 (NANITE_CLOTH_VERTEX_MASK), with NANITE_CLOTH_FIXED_VERTEX_BIT on kinematic
// vertices, the clothing asset index in the first index (NANITE_CLOTH_ASSET_SHIFT) and NANITE_CLOTH_SMOOTH_TRANSITION_BIT in the second.
#define NANITE_CLOTH_RECORD_BYTES			80u
#define NANITE_CLOTH_NO_POSE				0xFFFFFFFFu
#define NANITE_CLOTH_MAX_ASSETS				127u
#define NANITE_CLOTH_MAX_VERTICES			0x1000000u
#define NANITE_CLOTH_VERTEX_MASK			0x00FFFFFFu
#define NANITE_CLOTH_ASSET_SHIFT			24u
#define NANITE_CLOTH_ASSET_MASK				0x7Fu
#define NANITE_CLOTH_SMOOTH_TRANSITION_BIT	0x40000000u
#define NANITE_CLOTH_FIXED_VERTEX_BIT		0x80000000u

struct FSkinningHeader
{
	UINT_TYPE HierarchyBufferOffset   : SKINNING_BUFFER_HIERARCHY_OFFSET_BITS;
	UINT_TYPE TransformBufferOffset   : SKINNING_BUFFER_TRANSFORM_OFFSET_BITS;
	UINT_TYPE ObjectSpaceBufferOffset : SKINNING_BUFFER_OBJECT_SPACE_OFFSET_BITS;
	UINT_TYPE MaxTransformCount       : 16;
	UINT_TYPE CurrentTransformSlot    : 1;
	UINT_TYPE MaxInfluenceCount       : SKINNING_BUFFER_INFLUENCE_BITS;
	UINT_TYPE bHasScale               : 1;
	UINT_TYPE bIsRefPose              : 1;
	UINT_TYPE bHasNaniteCloth         : 1;
	UINT_TYPE bHasNaniteDeformation   : 1;
	// The UV channel of the mesh the Nanite deformation atlas is laid out over, valid with bHasNaniteDeformation
	UINT_TYPE NaniteDeformationUVChannel : 2;
	UINT_TYPE Unused                  : 2;
	// Nanite recompute tangents: bit N is set when material index N (clamped to 31) belongs to a LOD0 section with bRecomputeTangent.
	// Stored per material slot by design: Nanite triangles only carry a material index (no section index), so sections sharing a
	// slot share one setting (see ComputeNaniteRecomputeTangentsMaterialMask, which warns on conflicts).
	UINT_TYPE RecomputeTangentsMaterialMask : 32;
	// Nanite recompute tangents vertex color mask, 2 bits per material index (0-15, then 16-31): 0 none, 1 red, 2 green, 3 blue.
	UINT_TYPE RecomputeTangentsVertexMask0 : 32;
	UINT_TYPE RecomputeTangentsVertexMask1 : 32;
	// Nanite cloth: byte offset of the primitive's cloth record (NANITE_CLOTH_RECORD_*), valid with bHasNaniteCloth.
	UINT_TYPE NaniteClothRecordOffset : 32;
	// Nanite deformation atlas, valid with bHasNaniteDeformation: the primitive's tile (x in the low byte, y in the high byte, in tiles) and
	// the largest distance the atlas moves a vertex before skinning, as a half float rounded up.
	UINT_TYPE NaniteDeformationTile     : 16;
	UINT_TYPE NaniteDeformationMaxDelta : 16;
	// The frame (Scene.Skinning.FrameNumber) the previous atlas holds the primitive's deltas of the frame before; in any other frame the
	// deltas didn't change, so the atlas stands in for the previous one.
	UINT_TYPE NaniteDeformationPreviousFrame : 32;
};

// Nanite deformation atlas: tiles of Scene.Skinning.NaniteDeformationAtlasTileSize texels, xyz the position delta in local space before
// skinning, w above 0 on the texels a triangle of the mesh covers in its deformation UV channel and 0 on the others: the size of the texel
// on the rest surface along x. The mesh build picks that channel: one whose triangles don't overlap, generated when the mesh has none. The
// normal atlas has the same tiles, with the delta to add to the normal before skinning in xyz and the size of the texel along y in w, and
// the previous atlas the position deltas of the frame before, with w 1 on covered texels. Scene.Skinning.NaniteDeformationCurvature has the same tiles at a fraction of the size,
// with mips down to one texel per tile: the largest second difference of the position deltas per squared distance on the rest surface
// under each texel.
#define NANITE_DEFORMATION_ATLAS_MAX_TILES_PER_AXIS			256u
#define NANITE_DEFORMATION_CURVATURE_DOWNSAMPLE_LOG2		2u

#endif // defined(__cplusplus) || COMPILER_SUPPORTS_HLSL2021

#if USE_COMPRESSED_BONE_TRANSFORM
struct FCompressedBoneTransform
{
	UINT_TYPE Data[8];
};
#else
#if defined(__cplusplus)
#define FCompressedBoneTransform FMatrix3x4
#else
#define FCompressedBoneTransform float3x4
#endif
#endif

#if USE_COMPRESSED_BONE_TRANSFORM

#define COMPRESSED_BONE_TRANSFORM_PIXEL_FORMAT PF_Unknown 
#define FPersistentCompressedBoneTransformBuffer TPersistentByteAddressBuffer<FCompressedBoneTransform>
#define FCompressedBoneTransformBufferScatterUploader TByteAddressBufferScatterUploader<FCompressedBoneTransform>
#define FCompressedBoneTransformBuffer ByteAddressBuffer
#define FCompressedBoneTransformRWBuffer RWByteAddressBuffer

#define SHADER_PARAMETER_COMPRESSED_BONE_TRANSFORM_SRV(Name) SHADER_PARAMETER_SRV(ByteAddressBuffer, Name)
#define SHADER_PARAMETER_RDG_COMPRESSED_BONE_TRANSFORM_SRV(Name) SHADER_PARAMETER_RDG_BUFFER_SRV(ByteAddressBuffer, Name)
#define SHADER_PARAMETER_RDG_COMPRESSED_BONE_TRANSFORM_UAV(Name) SHADER_PARAMETER_RDG_BUFFER_UAV(RWByteAddressBuffer, Name)

#else

#define COMPRESSED_BONE_TRANSFORM_PIXEL_FORMAT PF_A32B32G32R32F
#define FPersistentCompressedBoneTransformBuffer TPersistentFloat4Buffer<FCompressedBoneTransform>
#define FCompressedBoneTransformBufferScatterUploader TFloat4BufferScatterUploader<FCompressedBoneTransform>
#define FCompressedBoneTransformBuffer Buffer<float4>
#define FCompressedBoneTransformRWBuffer RWBuffer<float4>

#define SHADER_PARAMETER_COMPRESSED_BONE_TRANSFORM_SRV(Name) SHADER_PARAMETER_SRV(Buffer<float4>, Name)
#define SHADER_PARAMETER_RDG_COMPRESSED_BONE_TRANSFORM_SRV(Name) SHADER_PARAMETER_RDG_BUFFER_SRV(Buffer<float4>, Name)
#define SHADER_PARAMETER_RDG_COMPRESSED_BONE_TRANSFORM_UAV(Name) SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<float4>, Name)

#endif

#ifdef __cplusplus

#include "Matrix3x4.h"

#define REF_POSE_TRANSFORM_PROVIDER_GUID 0x665207E7, 0x449A4FB1, 0xA298F7AD, 0x8F989B11
#define ANIM_BANK_GPU_TRANSFORM_PROVIDER_GUID 0xA5C0027A, 0x8F884C7C, 0x9312F138, 0x71A9300F
#define ANIM_BANK_CPU_TRANSFORM_PROVIDER_GUID 0xE7D6173D, 0x246F431A, 0x912D384E, 0x156C0D2C
#define ANIM_SEQUENCE_GPU_TRANSFORM_PROVIDER_GUID 0x5CFA81C1, 0xF3D8486B, 0x81FF23D3, 0x72EB523F
#define ANIM_RUNTIME_TRANSFORM_PROVIDER_GUID 0xF1508490, 0xFCC24BB9, 0xA9F277B3, 0x1AF766F0
#define ANIM_MESH_OBJECT_TRANSFORM_PROVIDER_GUID 0x1073C0C5, 0xB981F6FD, 0xBF41B1C2, 0xC4BA0C50

inline void StoreCompressedBoneTransform(FCompressedBoneTransform& CompressedTransform, const FMatrix44f& Transform)
{
#if USE_COMPRESSED_BONE_TRANSFORM
	//TODO: Optimize
	*(FVector3f*)&CompressedTransform.Data[0] = Transform.GetOrigin();

	float Tmp[8] = { Transform.M[0][0], Transform.M[0][1], Transform.M[0][2], Transform.M[1][0],
					 Transform.M[1][1], Transform.M[1][2], Transform.M[2][0], Transform.M[2][1] };

	uint16* Ptr = (uint16*)&CompressedTransform.Data[3];

	FPlatformMath::VectorStoreHalf(&Ptr[0], &Tmp[0]);
	FPlatformMath::VectorStoreHalf(&Ptr[4], &Tmp[4]);
	FPlatformMath::StoreHalf(&Ptr[8], Transform.M[2][2]);
	Ptr[9] = 0;
#else
	Transform.To3x4MatrixTranspose((float*)&CompressedTransform);
#endif
}

inline void StoreCompressedBoneTransform(FCompressedBoneTransform* CompressedTransform, const FMatrix44f& Transform)
{
	StoreCompressedBoneTransform(*CompressedTransform, Transform);
}

inline void StoreCompressedBoneTransform(FCompressedBoneTransform& CompressedTransform, const FMatrix3x4& Transform)
{
#if USE_COMPRESSED_BONE_TRANSFORM
	*(FVector3f*)&CompressedTransform.Data[0] = FVector3f(Transform.M[0][3], Transform.M[1][3], Transform.M[2][3]);

	float Tmp[8] = { Transform.M[0][0], Transform.M[1][0], Transform.M[2][0], Transform.M[0][1],
					 Transform.M[1][1], Transform.M[2][1], Transform.M[0][2], Transform.M[1][2] };

	uint16* Ptr = (uint16*)&CompressedTransform.Data[3];

	FPlatformMath::VectorStoreHalf(&Ptr[0], &Tmp[0]);
	FPlatformMath::VectorStoreHalf(&Ptr[4], &Tmp[4]);
	FPlatformMath::StoreHalf(&Ptr[8], Transform.M[2][2]);
	Ptr[9] = 0;
#else
	CompressedTransform = Transform;
#endif
}

inline void SetCompressedBoneTransformIdentity(FCompressedBoneTransform& Transform)
{
#if USE_COMPRESSED_BONE_TRANSFORM
	Transform.Data[0] = 0;			// Origin.X = 0
	Transform.Data[1] = 0;			// Origin.Y = 0
	Transform.Data[2] = 0;			// Origin.Z = 0
	Transform.Data[3] = 0x3C00u;	// XAxis.X = 1, XAxis.Y = 0
	Transform.Data[4] = 0;			// YAxis.Z = 0, YAxis.X = 0
	Transform.Data[5] = 0x3C00u;	// YAxis.Y = 1, YAxis.Z = 0
	Transform.Data[6] = 0;			// ZAxis.X = 0, ZAxis.Y = 0
	Transform.Data[7] = 0x3C00u;	// ZAxis.Z = 1
#else
	Transform.SetIdentity();
#endif
}

#endif
