// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/Array.h"
#include "Math/Color.h"
#include "Math/Transform.h"
#include "Math/UnrealMathUtility.h"
#include "Misc/FrameNumber.h"
#include "Misc/Guid.h"
#include "Misc/Optional.h"
#include "Templates/SharedPointer.h"
#include "UObject/NameTypes.h"
#include "UObject/WeakObjectPtr.h"
#include "UObject/WeakObjectPtrTemplates.h"

class UMaterialInterface;
class USkeletalMesh;
class UStaticMesh;

namespace UE
{
namespace AnimationGhosting
{

/** The kind of mesh a ghost instance draws; each type has its own pooled component class. */
enum class EGhostMeshType : uint8
{
	/** A static mesh at a world transform (UStaticMeshComponent). */
	StaticMesh,
	/** A skeletal mesh in a captured local-space bone pose (UPoseableMeshComponent). */
	SkeletalPose
};

/** Whether a ghost sits before or after the current frame, selecting PreColor vs PostColor. */
enum class EGhostSide : uint8
{
	Pre,
	Post
};

/**
 * Each ghost writes one bit of the custom-depth stencil through a write mask; masked stencil writes ignore
 * depth, so occluded ghosts still mark their pixels and the outline material can outline every ghost.
 */
constexpr int32 NumGhostOutlineBits = 8;

/** Outline bit (0..7) for an outline group; ghosts in the same group share a bit. */
inline int32 GetGhostOutlineBit(int32 OutlineGroup)
{
	return ((OutlineGroup % NumGhostOutlineBits) + NumGhostOutlineBits) % NumGhostOutlineBits;
}

/** How a ghost that lies inside another ghost of the same frame is drawn. */
enum class EGhostOverlay : uint8
{
	/** A normal ghost */
	None,
	/** Not drawn; it only takes clicks */
	PickOnly,
	/** Drawn over the scene in its ColorOverride, and takes clicks */
	Highlight
};

/** A ghost's own render choices, used instead of the ones in UAnimationGhostingSettings. */
struct FGhostRenderOverride
{
	bool bShowGhostedObject = true;
	bool bUseOriginalMaterials = false;
	bool bShowOutline = true;
	FLinearColor PreColor = FLinearColor::White;
	FLinearColor PostColor = FLinearColor::White;
};

/**
 * One ghost to draw. Clients describe where the ghost sits within their frame range; the
 * AnimationGhosting subsystem computes the final material color/opacity from
 * UAnimationGhostingSettings plus Side/FadeAlpha.
 */
struct FGhostInstanceDesc
{
	EGhostMeshType MeshType = EGhostMeshType::StaticMesh;

	/** Mesh to draw; required when MeshType is StaticMesh */
	TWeakObjectPtr<UStaticMesh> StaticMesh;

	/** Mesh to draw; required when MeshType is SkeletalPose */
	TWeakObjectPtr<USkeletalMesh> SkeletalMesh;

	/** Local-space bone transforms for SkeletalPose, one per bone of SkeletalMesh's reference skeleton */
	TSharedPtr<const TArray<FTransform>> BoneSpaceTransforms;

	/** World transform of the ghost (component transform for SkeletalPose) */
	FTransform WorldTransform = FTransform::Identity;

	/** Which side of the current frame this ghost is on */
	EGhostSide Side = EGhostSide::Post;

	/**
	 * Normalized distance from the current frame: 0 at the current frame, 1 at the last drawn
	 * frame on this ghost's side. Drives the StartingOpacity -> EndOpacity ramp.
	 */
	float FadeAlpha = 0.0f;

	/** When set, used instead of FadeAlpha for the StartingOpacity -> EndOpacity ramp (fill and outline). */
	TOptional<float> FadeAlphaOverride;

	/** Multiplies the fill opacity after the StartingOpacity -> EndOpacity ramp. */
	float OpacityScale = 1.0f;

	/** When set, used instead of the settings' Pre/Post color (or the original color when using original materials) */
	TOptional<FLinearColor> ColorOverride;

	/** The source's own materials, one per mesh material slot, used when the settings ask for original materials; overlays never use them */
	TArray<TWeakObjectPtr<UMaterialInterface>> OriginalMaterials;

	/**
	 * Vector parameter on OriginalMaterials[0] that takes OriginalColor with the ghost's opacity in alpha (e.g. a
	 * control shape's color); when set, that one material is applied to every slot. None leaves the materials as-is.
	 */
	FName OriginalColorParameter;
	FLinearColor OriginalColor = FLinearColor::White;

	/** Identifies the ghosted item within the submitting client (pick payload for ghost manipulation) */
	FGuid OwnerId;

	/** The sequencer frame this ghost was captured at (pick payload for ghost manipulation) */
	FFrameNumber Frame;

	/**
	 * Ghosts with the same group share an outline (stencil bit). Use a stable per-frame index so a
	 * ghost keeps its bit while scrubbing; consecutive groups get different bits.
	 */
	int32 OutlineGroup = 0;

	/** Whether the ghost can be clicked in the viewport (resolved back to OwnerId/Frame via UAnimationGhostingSubsystem::FindGhost) */
	bool bSelectable = false;

	/** Set for a ghost inside another ghost of its frame; it does not color the frame's outline or fill */
	EGhostOverlay Overlay = EGhostOverlay::None;

	/**
	 * When set, used instead of the settings' show, original material and Pre/Post color choices. Ghosts that share
	 * an outline group share one fill and outline choice, so give ghosts that differ in those separate groups.
	 */
	TOptional<FGhostRenderOverride> RenderOverride;
};

} // namespace AnimationGhosting
} // namespace UE
