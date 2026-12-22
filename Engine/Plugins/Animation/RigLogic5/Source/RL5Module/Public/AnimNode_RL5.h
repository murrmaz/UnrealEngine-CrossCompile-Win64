// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreMinimal.h"
#include "Animation/AnimNodeBase.h"

#include "AnimNode_RL5.generated.h"

// Evaluates the RigLogic 5 rig of the DNA3 asset attached to the component's skeletal mesh: controls and mesh region
// masks from the source pose's curves, joint attributes, morph target curves and animated map curves out. A node bound
// to no rig passes the source pose through. Each joint attribute the rig writes replaces the incoming pose's value: neutral
// plus the rig's delta.
USTRUCT(BlueprintInternalUseOnly)
struct FAnimNode_RL5 : public FAnimNode_Base
{
	GENERATED_BODY()

public:
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = Links)
	FPoseLink Source;

	// The last mesh LOD the rig is evaluated at; past it the node passes the source pose through. None evaluates every LOD.
	UPROPERTY(EditAnywhere, Category = Performance, meta = (DisplayName = "LOD Threshold"))
	int32 LODThreshold = INDEX_NONE;

	RL5MODULE_API FAnimNode_RL5();
	RL5MODULE_API virtual ~FAnimNode_RL5() override;
	// Takes the base, Source and LODThreshold alone: no binding is shared by two nodes.
	RL5MODULE_API FAnimNode_RL5(const FAnimNode_RL5& Other);
	RL5MODULE_API FAnimNode_RL5& operator=(const FAnimNode_RL5& Other);

	RL5MODULE_API virtual void Initialize_AnyThread(const FAnimationInitializeContext& Context) override;
	RL5MODULE_API virtual void CacheBones_AnyThread(const FAnimationCacheBonesContext& Context) override;
	RL5MODULE_API virtual void Update_AnyThread(const FAnimationUpdateContext& Context) override;
	RL5MODULE_API virtual void Evaluate_AnyThread(FPoseContext& Output) override;
	RL5MODULE_API virtual void GatherDebugData(FNodeDebugData& DebugData) override;
	virtual int32 GetLODThreshold() const override { return LODThreshold; }
	virtual bool NeedsOnInitializeAnimInstance() const override { return true; }
	RL5MODULE_API virtual void OnInitializeAnimInstance(const FAnimInstanceProxy* InProxy, const UAnimInstance* InAnimInstance) override;

	// Whether the node's last bind bound it to a rig, which its next evaluation evaluates; one bound on a mesh of another
	// bone layout than the required bones' - ahead of a swap with no initialization - reads bound while the node passes the
	// pose through, until the frame end's bind maps the new mesh. False from the node's release past its threshold on. Game
	// thread.
	RL5MODULE_API bool IsBound() const;
	// The rig LOD the node's last evaluation set; INDEX_NONE while unbound. Game thread, the component's evaluation joined.
	RL5MODULE_API int32 GetRigLOD() const;

private:
	friend struct FRL5SharedRigsTestSeam;
	struct FBinding;

	// Made by the first bind, on the game thread.
	TUniquePtr<FBinding> Binding;
};
