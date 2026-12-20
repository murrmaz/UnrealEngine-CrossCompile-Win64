// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Components/PoseableMeshComponent.h"
#include "Containers/ArrayView.h"
#include "Containers/Map.h"
#include "GameFramework/Actor.h"
#include "GhostTypes.h"
#include "Misc/Guid.h"
#include "UObject/ObjectPtr.h"
#include "GhostRenderActor.generated.h"

class UAnimationGhostingSettings;
class UMaterialInstanceDynamic;
class UMaterialInterface;
class UMeshComponent;
class UPrimitiveComponent;

/** Per-material-slot instances of a ghost's original materials that expose an opacity parameter. */
USTRUCT()
struct FGhostSlotFadeMaterials
{
	GENERATED_BODY()

	UPROPERTY()
	TArray<TObjectPtr<UMaterialInstanceDynamic>> FadeMIDs;
};

namespace UE::AnimationGhosting
{

/** What the screen-space pass draws for the ghosts writing each outline stencil bit. */
struct FGhostOutlineBits
{
	FGhostOutlineBits()
	{
		for (int32 Bit = 0; Bit < NumGhostOutlineBits; ++Bit)
		{
			Fades[Bit] = 1.0f;
			Colors[Bit] = FLinearColor::Transparent;
			bFill[Bit] = false;
			bOutline[Bit] = false;
		}
	}

	/** 0 = current frame, 1 = far frame */
	float Fades[NumGhostOutlineBits];
	/** Ghost color, with its opacity scale in alpha */
	FLinearColor Colors[NumGhostOutlineBits];
	/** Whether the bit's ghosts draw the flat fill and the outline */
	bool bFill[NumGhostOutlineBits];
	bool bOutline[NumGhostOutlineBits];
	bool bAnyFill = false;
	bool bAnyOutline = false;
};

} // namespace UE::AnimationGhosting

/** Poseable mesh whose bounds enclose the posed bones, so a ghost posed away from its component origin is not culled. */
UCLASS(NotPlaceable, Transient)
class UGhostPoseableMeshComponent : public UPoseableMeshComponent
{
	GENERATED_BODY()

public:
	//~ Begin USceneComponent Interface
	virtual FBoxSphereBounds CalcBounds(const FTransform& LocalToWorld) const override;
	//~ End USceneComponent Interface
};

/**
 * Per-world storage for pooled ghost mesh components, owned by UAnimationGhostingSubsystem.
 * Static ghosts use UStaticMeshComponent slots and skeletal pose ghosts use UPoseableMeshComponent
 * slots. Components are hidden rather than destroyed when released and are matched to new ghosts
 * by asset, so scrubbing only updates transforms, poses and material parameters.
 */
UCLASS(NotPlaceable, Transient)
class AGhostRenderActor : public AActor
{
	GENERATED_BODY()

public:
	AGhostRenderActor();

	/**
	 * When r.CustomDepth is not 3 (Enabled with Stencil), which ghost outlines and fills need: sets it to 3 if the
	 * settings allow, otherwise logs a warning and shows a notification that offers to set it, once per session.
	 */
	static void EnsureCustomStencilEnabled();

	/** Replace the client's ghosts, matching new ghosts to in-use components by mesh type and asset. */
	void SetGhostsForClient(const FGuid& ClientId, TArrayView<const UE::AnimationGhosting::FGhostInstanceDesc> Ghosts);

	/** Hide and reclaim every component the client is using. */
	void ReleaseAllForClient(const FGuid& ClientId);

	bool HasGhostsForClient(const FGuid& ClientId) const;

	/** True if any client currently has ghosts in use (drives whether the outline pass runs). */
	bool HasAnyGhosts() const;

	/** Re-apply colors/opacity/outline from settings to all in-use components. */
	void RefreshRenderSettings();

	/** Fade, color, fill and outline of each outline stencil bit, taken from the in-use ghosts writing it. */
	UE::AnimationGhosting::FGhostOutlineBits GetOutlineBits(const UAnimationGhostingSettings* Settings) const;

	/** Finds the in-use, selectable ghost drawn by Component. */
	bool FindGhost(const UPrimitiveComponent* Component, FGuid& OutClientId, FGuid& OutOwnerId, FFrameNumber& OutFrame) const;

#if WITH_EDITOR
	// AActor interface
	virtual bool IsSelectable() const override { return false; }
#endif

private:
	/** Render inputs kept per slot so RefreshRenderSettings can recompute materials without a re-submission. */
	struct FGhostSlotState
	{
		UE::AnimationGhosting::EGhostSide Side = UE::AnimationGhosting::EGhostSide::Post;
		float FadeAlpha = 0.0f;
		float OpacityScale = 1.0f;
		TOptional<FLinearColor> ColorOverride;
		/** Frame the slot last showed, used to keep a frame's ghost in the same slot while scrubbing. */
		FFrameNumber Frame;
		/** Custom-depth stencil bit this slot writes for its outline. */
		int32 OutlineBit = 0;
		/** Pose last pushed to a skeletal slot, so an unchanged pose isn't re-applied. */
		TSharedPtr<const TArray<FTransform>> AppliedPose;
		/** Client and ghost owner the slot is drawing, for viewport picking. */
		FGuid ClientId;
		FGuid OwnerId;
		bool bSelectable = false;
		UE::AnimationGhosting::EGhostOverlay Overlay = UE::AnimationGhosting::EGhostOverlay::None;
		TOptional<UE::AnimationGhosting::FGhostRenderOverride> RenderOverride;
		/** Original materials and color from the ghost desc. */
		TArray<TWeakObjectPtr<UMaterialInterface>> OriginalMaterials;
		FName OriginalColorParameter;
		FLinearColor OriginalColor = FLinearColor::White;
		/** What is currently assigned to the mesh, so materials are only re-set when this changes. */
		bool bMaterialsAssigned = false;
		bool bAssignedOriginal = false;
		TArray<TWeakObjectPtr<UMaterialInterface>> AssignedOriginalMaterials;
		FName AssignedOriginalColorParameter;
		/** Opacity parameter driven on each assigned original material (None where the material can't fade). */
		TArray<FName> OriginalOpacityParameters;
	};

	/** The slot's render override, or the same choices read from the settings. */
	static UE::AnimationGhosting::FGhostRenderOverride GetSlotLook(const FGhostSlotState& State, const UAnimationGhostingSettings* Settings);

	int32 AcquireSlot(UE::AnimationGhosting::EGhostMeshType MeshType);
	void ReleaseSlot(int32 SlotIndex);
	void ApplySlot(int32 SlotIndex, const UE::AnimationGhosting::FGhostInstanceDesc& Desc, const UAnimationGhostingSettings* Settings);
	void ApplyRenderState(int32 SlotIndex, const UAnimationGhostingSettings* Settings);

	/** Assigns the ghost material or the original materials to the slot's mesh, when that choice or the materials changed. */
	void AssignMaterials(int32 SlotIndex, const UAnimationGhostingSettings* Settings);

	/** Scalar opacity parameter of a translucent material, or None (with a one-time warning) if it can't fade. */
	FName FindOpacityParameter(UMaterialInterface* Material);

	/** The mesh asset a slot is showing (static or skeletal mesh). */
	const UObject* GetSlotAsset(int32 SlotIndex) const;

	TArray<int32>& GetFreeSlots(UE::AnimationGhosting::EGhostMeshType MeshType);

	/** Destroy hidden components above each type's high-water mark. */
	void TrimPool();

	UMaterialInterface* GetGhostBaseMaterial();

	// Parallel arrays indexed by slot
	UPROPERTY()
	TArray<TObjectPtr<UMeshComponent>> PooledComponents;
	UPROPERTY()
	TArray<TObjectPtr<UMaterialInstanceDynamic>> GhostMIDs;
	/** Instance of the original material for slots whose original color parameter carries color and opacity. */
	UPROPERTY()
	TArray<TObjectPtr<UMaterialInstanceDynamic>> OriginalMIDs;
	/** Instances of original materials driven through their own opacity parameter. */
	UPROPERTY()
	TArray<FGhostSlotFadeMaterials> OriginalFadeMaterials;

	/** Opacity parameter found on each original material (None if it can't fade); each material is checked and warned about once. */
	TMap<TWeakObjectPtr<UMaterialInterface>, FName> OpacityParameterCache;
	TArray<UE::AnimationGhosting::EGhostMeshType> SlotTypes;
	TArray<FGhostSlotState> SlotStates;

	TArray<int32> FreeStaticSlots;
	TArray<int32> FreeSkeletalSlots;
	TMap<FGuid, TArray<int32>> InUseByClient;

	UPROPERTY()
	TObjectPtr<UMaterialInterface> GhostBaseMaterial;

	bool bWarnedPoseMismatch = false;
};
