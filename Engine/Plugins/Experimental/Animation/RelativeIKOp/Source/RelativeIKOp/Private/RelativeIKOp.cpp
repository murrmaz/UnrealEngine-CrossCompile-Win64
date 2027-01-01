// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "RelativeIKOp.h"

#include "RelativeBodyAttribDataHelper.h"
#include "RelativeBodyPhysicsHelpers.h"
#include "RelativeBodyTransform.h"
#include "RelativeBodyVolumeHelpers.h"
#include "RelativeConstraintSolver.h"
#include "RelativeIKCVars.h"
#include "RelativePinHelpers.h"
#include "Animation/Skeleton.h"
#include "Components/SceneComponent.h"
#include "Components/SkeletalMeshComponent.h"
#include "Components/StaticMeshComponent.h"
#include "Engine/SkeletalMesh.h"
#include "SkeletalMeshEngineData.h"
#include "Engine/StaticMesh.h"
#include "PhysicsEngine/PhysicsAsset.h"
#include "PhysicsEngine/SkeletalBodySetup.h"
#include "Retargeter/IKRetargetProcessor.h"
#include "Retargeter/RetargetOps/RunIKRigOp.h"

#if WITH_EDITOR
#include "PrimitiveDrawingUtils.h"
#endif

#include UE_INLINE_GENERATED_CPP_BY_NAME(RelativeIKOp)

#define LOCTEXT_NAMESPACE "RelativeIKOp"

// --- FIKRetargetRelativeIKOpSettings Implementations ---

const UClass* FIKRetargetRelativeIKOpSettings::GetControllerType() const
{
	return UIKRetargetRelativeIKController::StaticClass();
}

void FIKRetargetRelativeIKOpSettings::CopySettingsAtRuntime(const FIKRetargetOpSettingsBase* InSettingsToCopyFrom)
{
	static TArray<FName> PropertiesToIgnore = {};
	FIKRetargetOpBase::CopyStructProperties(
		FIKRetargetRelativeIKOpSettings::StaticStruct(),
		InSettingsToCopyFrom,
		this,
		PropertiesToIgnore);
}

#if WITH_EDITOR
USkeleton* FIKRetargetRelativeIKOpSettings::GetSkeleton(const FName InPropertyName)
{
	// TODO: This is a little misleading this will hit on ANY prop named sourcebone
	if (InPropertyName == GET_MEMBER_NAME_CHECKED(FRelativeNodeSettingEntry, SourceBone))
	{
		return const_cast<USkeleton*>(SourceSkeletonAsset);
	}
	
	// if (InPropertyName == GET_MEMBER_NAME_CHECKED(FPinBoneSettings, SourceBone))
	// {
	// 	return const_cast<USkeleton*>(SourceSkeletonAsset);
	// }
	
	// Same as above, any targetbone had better want the target skel
	if (InPropertyName == GET_MEMBER_NAME_CHECKED(FDebugAttachMesh, TargetBone))
	{
		return const_cast<USkeleton*>(TargetSkeletonAsset);
	}
	
	return const_cast<USkeleton*>(TargetSkeletonAsset);
}
#endif //WITH_EDITOR

// --- FIKRetargetRelativeIKOp Implementations ---

bool FIKRetargetRelativeIKOp::Initialize(
	const FIKRetargetProcessor& InProcessor,
	const FRetargetSkeleton& InSourceSkeleton,
	const FTargetSkeleton& InTargetSkeleton,
	const FIKRetargetOpBase* InParentOp,
	FIKRigLogger& InLog)
{
	bIsInitialized = false;

	// this op requires a parent to supply an IK Rig
	if (!ensure(InParentOp))
	{
		return false;
	}

	// validate that an IK rig has been assigned
	const FIKRetargetRunIKRigOp* ParentRigOp = reinterpret_cast<const FIKRetargetRunIKRigOp*>(InParentOp);
	if (!ParentRigOp || ParentRigOp->Settings.IKRigAsset == nullptr)
	{
		InLog.LogWarning( FText::Format(
		LOCTEXT("MissingIKRig", "{0}, is missing an IK rig. No goals can be updated. "), FText::FromName(GetName())));
		return false;
	}
	
	if (!Settings.SourcePhysicsAssetOverride || !Settings.TargetPhysicsAssetOverride)
	{
		InLog.LogWarning( FText::Format(
		LOCTEXT("MissingPhysicsAssets", "{0}: Both Source and Target Physics Assets must be specified. "), FText::FromName(GetName())));
		return false;
	}
	
	TargetPhysicsAsset = Settings.TargetPhysicsAssetOverride;
	
	const FName SourcePelvisBone = InProcessor.GetPelvisBone(ERetargetSourceOrTarget::Source, ERetargetOpsToSearch::ProcessorOps);
	const int32 SourcePelvisBoneIndex = InSourceSkeleton.FindBoneIndexByName(SourcePelvisBone);
	
	SourceRootBoneIndex = INDEX_NONE;
	if (SourcePelvisBoneIndex != INDEX_NONE)
	{
		SourceRootBoneIndex = FindRootBoneIndex(InSourceSkeleton, SourcePelvisBoneIndex);
	}

	// Resolve target pelvis + its subtree, used by IntersectPushOut to translate the whole lower
	// body (rather than just the glued node) for body-floor pushout. Optional: if not found, body-floor
	// pushout is simply skipped at runtime rather than failing Initialize.
	const FName TargetPelvisBone = InProcessor.GetPelvisBone(ERetargetSourceOrTarget::Target, ERetargetOpsToSearch::ProcessorOps);
	TargetPelvisBoneIndex = InTargetSkeleton.FindBoneIndexByName(TargetPelvisBone);
	TargetPelvisSubtree.Init(false, InTargetSkeleton.BoneNames.Num());
	if (TargetPelvisBoneIndex != INDEX_NONE)
	{
		TArray<int32> TargetPelvisChildIndices;
		InTargetSkeleton.GetChildrenIndicesRecursive(TargetPelvisBoneIndex, TargetPelvisChildIndices);
		for (const int32 ChildIdx : TargetPelvisChildIndices)
		{
			TargetPelvisSubtree[ChildIdx] = true;
		}
	}

	InitializeBoneChainInfo(InProcessor, ParentRigOp);
	InitializeSkelInfo(InSourceSkeleton, InTargetSkeleton);
	
	// Add all pin bones to the source/target skel lookup tables
	InitializePinData(InProcessor);
	
	// Set up runtime graph data and set up runtime frame edge alloc size (doesn't change)
	InitializeRuntimeGraph(InProcessor, ParentRigOp);
	
	// Set up (runtime) volume data
	InitializeRuntimeVolumes(InProcessor);

	// Pole vector chains (uses the same physics asset as the intersect volumes)
	TArray<const FResolvedBoneChain*> TargetChains;
	CacheBoneChains.GenerateValueArray(TargetChains);
	const UPhysicsAsset* TargetIntersectAsset = (Settings.IntersectPhysicsAssetOverride) ? Settings.IntersectPhysicsAssetOverride : TargetPhysicsAsset;
	UE::PoleVectorIntersect::FPoleVectorChainCache::BuildChainCaches(PoleVectorChainCaches, Settings.PoleVectorSettings, TargetIntersectAsset, TargetChains, InTargetSkeleton);
	
#if WITH_EDITOR
	SetupDebugAttachComponents();
#endif
	
	ResetNotifyCache();

	// TODO: Possibly put this in general reset function
	// Force delta-data reset on reinit
	NodeDeltaData.Reset();
	EdgeNodeDeltaData.Reset();
	bForceReset = true;
	bPropDampingInitialized = false;
	bResetAnimEdge = false;
	
	bIsInitialized = true;
	return bIsInitialized;
}

void FIKRetargetRelativeIKOp::Run(
	FIKRetargetProcessor& InProcessor,
	const double InDeltaTime,
	const TArray<FTransform>& InSourceGlobalPose,
	TArray<FTransform>& OutTargetGlobalPose)
{
#if WITH_EDITOR
	ResetDebugInfo();
#endif //WITH_EDITOR

	// Reset unconditionally so a disabled/early-returning frame never leaves a stale delta for
	// RunAfterParent to reapply.
	PendingBodyFloorPushoutMag = 0.0;
	PendingBodyFloorDelta = FVector::ZeroVector;

	if (InProcessor.IsIKForcedOff())
	{
		return;
	}

	if (!bIsInitialized)
	{
		return;
	}

	// Initialize pose overlay per-frame
	TargetPoseOverlay.Reset(OutTargetGlobalPose);
	// Clear target container
	NodeTargetContainer.Reset(0);
	
	// HACK to force reset whenever move to "emote-playing" override
	bForceReset = bForceReset || (!bResetAnimEdge && Settings.bResetAnimStart);
	bResetAnimEdge = Settings.bResetAnimStart;
	
	const double OpBlendAlpha = Settings.OpBlendAlpha * UE::RelativeIK::GetEditorBlendScale();
	// Skip most everything while hopefully keeping a reset hit until we turn op blend up
	if (FMath::IsNearlyZero(OpBlendAlpha))
	{
		return;
	}
	
	// TODO: Move these to root representation instead of using deltas
	const bool bValidRoot = (SourceRootBoneIndex != INDEX_NONE);
	const FQuat SourceRootRot = (bValidRoot) ? InSourceGlobalPose[SourceRootBoneIndex].GetRotation() : FQuat::Identity;
	const FQuat SourceRootRef = (bValidRoot && SourceInitPose) ? SourceInitPose->GlobalPose[SourceRootBoneIndex].GetRotation() : FQuat::Identity;
	// const FQuat TargetRootRot = (bValidRoot) ? OutTargetGlobalPose[TargetRootBoneIndex].GetRotation() : FQuat::Identity;
	if (bForceReset)
	{
		PrevSourceRootRot = SourceRootRot;
	}
	const FQuat SourceRootDelta = SourceRootRot * PrevSourceRootRot.Inverse();
	SourceRootRefDelta = SourceRootRot * SourceRootRef.Inverse();
	PrevSourceRootRot = SourceRootRot;
	// const FQuat TargetRootDelta = TargetRootRot * PrevTargetRootRot.Inverse();
	
	if (Settings.bUseNotifyAnnotations)
	{
		LoadAttribsFromNotifyCache();
		bValidBakeData = !BakeFrameData.LocalPairPts.IsEmpty();
	}
	bUseBakedData = bValidBakeData && !Settings.bDebugUseRunTimeOnly;
	
	// NOTE: baked pair data is already populated, but we compute runtime data later
	const FRelativeBodyGraphData& GraphData = (bUseBakedData) ? BakeGraphData : RuntimeGraphData;
	
	// TODO: Prune edges/nodes (at least for runtime graph), need bookkeeping for delta data
	// Possibly build merged graph here (profile graph build cost vs. reduced edge count)

	// Reset Frame bone constraints
	FrameBoneConstraints.Reset();

	// Initialize per-frame node data
	SetupNodeFrameData(GraphData, InProcessor, InSourceGlobalPose, TargetPoseOverlay);
	// Initialize (if reset) cross-frame node delta data
	SetupNodeDeltaData(GraphData, InSourceGlobalPose);
	if (!bUseBakedData)
	{
		// Allow runtime settings to force pins fixed
		for (int32 PinIdx = 0; PinIdx < PinBoneData.Num(); ++PinIdx)
		{
			FRelativePinBoneData& PinData = PinBoneData[PinIdx];
			const int32 NodeIdx = PinNodeFrameIndex[PinIdx];
			if (NodeIdx == INDEX_NONE)
			{
				continue;
			}
			RuntimeGraphData.Nodes[NodeIdx].bForceFixed = PinData.bIsForceFixed;
		}								
	}
	
	// Apply root rotation to accumulator delta
	for (int32 NodeIdx=0; NodeIdx < NodeFrameData.Num(); ++NodeIdx)
	{
		NodeDeltaData[NodeIdx].AccumDeltaPos = SourceRootDelta.RotateVector(NodeDeltaData[NodeIdx].AccumDeltaPos);
		NodeDeltaData[NodeIdx].AccumPushOutPos = SourceRootDelta.RotateVector(NodeDeltaData[NodeIdx].AccumPushOutPos);
		NodeDeltaData[NodeIdx].PrevIntersectDelta = SourceRootDelta.RotateVector(NodeDeltaData[NodeIdx].PrevIntersectDelta);
	}
	
	// Drop floor node edges if floor is flipped relative to gravity
	VerifyFloorNode(GraphData);
	
	// Initialize targets (movable nodes)
	SetupRelativeIKTargets(GraphData, InProcessor);
	
	FIKRigGoalContainer& GoalContainer = InProcessor.GetIKRigGoalContainer();
	TArray<FIKRigGoal>& IKGoals = GoalContainer.GetGoalArray();

	// Setup pinned prop bones in target using pin bone settings
	PreupdatePins(TargetPoseOverlay, InProcessor, InSourceGlobalPose, SourceRootRefDelta);
	
	// TODO: Potentially enable/re-write this to solve from prev goal positions
	// PreupdateTargetOverlayTransforms(TargetPoseOverlay, IKGoals);
	
	// Copy/or just "init" active edge data only to use for pair constraints
	ActiveFrameData.LocalPairPts.SetNumUninitialized(2*NodeTargetContainer.NumActiveEdges());
	const double SourceScale = InProcessor.GetSourceScaleFactor();
	if (!bUseBakedData)
	{
		// TODO: Also need runtime setup, such as pin-bounds loaded in here (or update in target pin update above)
		// Compute runtime closest points for constraint solver
		ComputeRuntimePairData(ActiveFrameData, GraphData, InSourceGlobalPose, SourceScale, InDeltaTime);
	}
	else
	{
		// Just copy from baked data 
		for (int32 ActiveEdgeIdx : NodeTargetContainer.GetActiveEdges())
		{
			const int32 EdgeIdx = NodeTargetContainer.GetEdgeIdx(ActiveEdgeIdx);
			ActiveFrameData.LocalPairPts[2*ActiveEdgeIdx+0] = BakeFrameData.LocalPairPts[2*EdgeIdx+0];
			ActiveFrameData.LocalPairPts[2*ActiveEdgeIdx+1] = BakeFrameData.LocalPairPts[2*EdgeIdx+1];
		}
	}
	
	FQuat FloorOrient;
	FVector FloorOffset;
	GetFloorData(FloorOrient, FloorOffset);
	
	// Setup context for constraint computations/solver
	FRelativeConstraintsContext SolverContext = {
		InSourceGlobalPose,
		TargetPoseOverlay,
		GraphData,
		ActiveFrameData,
		NodeTargetContainer,
		NodeFrameData,
		EdgeFrameData,
		NodeDeltaData
	};
	
	// Setup compute constraint params
	FRelativeConstraintComputeParams ComputeParams = {
		Settings.bDebugDraw,
		Settings.bIgnoreSourceScale,
		Settings.DistanceWeightMode,
		Settings.DistanceThreshold,
		Settings.DistHalfPointLambda,
		Settings.FeasibilityLengthBias,
		0.5,
		Settings.FloorThreshold,
		Settings.FloorConstraintScalar,
		FloorOrient,
		FloorOffset,
		Settings.FloorPlantPredictionRate,
		Settings.FloorPlantWeightMultiplier,
		Settings.SourcePlantWeightBlend
	};
	
	// Compute retarget local space pairs
	TArray<FNodeFloorResult> FloorResults;
	ComputePairConstraints(FrameBoneConstraints, FloorResults, SolverContext, ComputeParams, SourceScale);
	
	if (Settings.bApplyImportanceWeighting)
	{
		FRelativeConstraintAmplifyParams AmpParams = {
			Settings.AmplifyCloseThreshold,
			Settings.AmplifyCloseDistance,
			Settings.AmplifyScale,
			Settings.ImportanceWeightBlend
		};
		
		AmplifyConstraintWeights(FrameBoneConstraints, SolverContext, AmpParams);
	}

	// Apply (user) weights for edge/nodes
	ApplyEdgeWeights(GraphData);
	
	// TODO: Potentially move this back into solver and just compute internally
	// Setup velocities for solver (prop damping)
	TArray<FVector> Velocity;
	Velocity.Init(FVector::ZeroVector, NodeFrameData.Num());
	for (int32 NodeIdx=0; NodeIdx<NodeFrameData.Num(); ++NodeIdx)
	{
		int32 SourceBoneIdx = NodeFrameData[NodeIdx].SourceSkelIndex;
		if (!InSourceGlobalPose.IsValidIndex(SourceBoneIdx))
		{
			continue;
		}
		
		const FVector BoneLoc = InSourceGlobalPose[SourceBoneIdx].GetLocation();
		const FVector BoneDelta = BoneLoc - NodeDeltaData[NodeIdx].PrevSourceLocation;
		// Velocity[NodeIdx] = (!FMath::IsNearlyZero(InDeltaTime)) ? BoneDelta / InDeltaTime : FVector::ZeroVector;
		Velocity[NodeIdx] = BoneDelta;
	}
	
	// Pull solver params from op settings
	const double DampStepScale = TimeStepScale(InDeltaTime);
	FRelativeConstraintSolverParams SolverParams{
		Settings.ContributionSumWeight,
		Settings.MultiBoneRegularization,
		Settings.PropBoneRegularization,
		Settings.PropScalarLearningRate,
		Settings.PropScalarRange,
		Settings.PropScalarDamping,
		Settings.PropDampingLearningRate,
		Settings.PropDampingRange,
		DampStepScale,
	};
	
	// Update bone goals to relative IK positions
	TArray<FRelativeConstraintSolveResult> SolveDeltas;
	// Apply prop damping if enabled and have already done initial solve (otherwise do normal solve)
	const bool bApplyDamping = Settings.bSolveWithPropDamping && bPropDampingInitialized;
	SolveConstraints(SolveDeltas, FrameBoneConstraints, SolverContext, Velocity, SolverParams, Settings.bSolveWithPropScale, bApplyDamping);
	
#if WITH_EDITOR
	// Have to get pair spaces before overlay is updated
	TArray<FDebugConstraintSpace> ConstraintSpaces;
	BuildSolverPairSpaceDebugInfo(
		ConstraintSpaces,
		FrameBoneConstraints,
		NodeTargetContainer,
		GraphData,
		NodeFrameData,
		TargetPoseOverlay);
	
#endif //WITH_EDITOR
	
	// Compute target locations for 
	TArray<FVector> TargetLocs;
	LoadTargetLocations(TargetLocs, IKGoals);
	
	// Update pose overlay from (solved) deltas
	ApplyConstraintDeltas(SolverContext, SolveDeltas, TargetLocs);
	
	DampedPropClusterTargets.Reset();
	TArray<FVector> IntersectDeltas;
	if (Settings.bEnableIntersectPushOut)
	{
		// Setup dead-blend for the intersection
		TArray<FVector> SolveLocations;
		SolveLocations.Reset(NodeTargetContainer.NumTargets());
		for (int32 TargetIdx=0; TargetIdx < NodeTargetContainer.NumTargets(); ++TargetIdx)
		{
			const int32 NodeTargetIdx = NodeTargetContainer.GetNodeIndex(TargetIdx);
			const int32 TargetBoneIdx = NodeFrameData[NodeTargetIdx].TargetSkelIndex;
			const FVector SolvePos = TargetPoseOverlay[TargetBoneIdx].GetLocation();
			SolveLocations.Add(SolvePos);
		}
		
		// Only skip intersect (not dead-blend) if intersection scale turned to 0
		if (!FMath::IsNearlyZero(Settings.IntersectOffsetScale))
		{
			// Apply pushout (stores in pose overlay)
			IntersectPushOut(GraphData, FloorResults, TargetPoseOverlay, InProcessor, InSourceGlobalPose, InDeltaTime);
		}
		
		if (!Settings.bDryRun || !Settings.bDebugDraw)
		{
			// IntersectBlendRate is the share blended per 30 fps frame; glue clusters holding a damped prop blend slower, so they follow
			// the prop's stored push-out smoothly
			const double DampedPropClusterBlendRate = 0.1;
			const double BlendAlpha = TimeStepGain(Settings.IntersectBlendRate, InDeltaTime);
			const double DampedPropClusterBlendAlpha = TimeStepGain(DampedPropClusterBlendRate, InDeltaTime);
			// Set up intersect deltas and dead-blend
			IntersectDeltas.Reset(NodeTargetContainer.NumTargets());
			for (int32 TargetIdx=0; TargetIdx < NodeTargetContainer.NumTargets(); ++TargetIdx)
			{
				const int32 NodeTargetIdx = NodeTargetContainer.GetNodeIndex(TargetIdx);
				const FVector SolvePos = SolveLocations[TargetIdx];
				const FVector PrevIntersectDelta = NodeDeltaData[NodeTargetIdx].PrevIntersectDelta;
				// Dead-blend (predicts current intersect from last frame)
				const FVector IntersectPred = SolvePos + PrevIntersectDelta;
			
				const int32 TargetBoneIdx = NodeFrameData[NodeTargetIdx].TargetSkelIndex;
				FTransform& TargetTfm = TargetPoseOverlay.OverlayTransform(TargetBoneIdx);
				const FVector TargetLoc = TargetTfm.GetLocation();
			
				// TODO: Dynamic blend alpha
				// const FVector IntersectDelta = TargetLoc - SolvePos;
				const bool bInDampedPropCluster = DampedPropClusterTargets.IsValidIndex(TargetIdx) && DampedPropClusterTargets[TargetIdx];
				const FVector BlendTarget = FMath::Lerp(IntersectPred, TargetLoc, bInDampedPropCluster ? DampedPropClusterBlendAlpha : BlendAlpha);
				TargetTfm.SetLocation(BlendTarget);
			
				IntersectDeltas.Add(BlendTarget - SolvePos);
			}
		}
	}
	
	// A damped prop's stored push-out decays while IntersectPushOut doesn't update it (prop not damped, push-out off,
	// PropDampingWithPushOut 0, or the prop isn't a target this frame, e.g. hidden), so it doesn't come back at full size later
	{
		TBitArray<> DampedNodeUpdated(false, NodeDeltaData.Num());
		for (int32 TargetIdx = 0; TargetIdx < NodeTargetContainer.NumTargets(); ++TargetIdx)
		{
			if (DampedPropClusterTargets.IsValidIndex(TargetIdx) && DampedPropClusterTargets[TargetIdx])
			{
				const int32 NodeTargetIdx = NodeTargetContainer.GetNodeIndex(TargetIdx);
				DampedNodeUpdated[NodeTargetIdx] = true;
			}
		}

		const double PushOutDecay = 1.0 - TimeStepGain(Settings.IntersectBlendRate, InDeltaTime);
		for (int32 NodeIdx = 0; NodeIdx < NodeDeltaData.Num(); ++NodeIdx)
		{
			if (!DampedNodeUpdated[NodeIdx])
			{
				NodeDeltaData[NodeIdx].AccumPushOutPos *= PushOutDecay;
			}
		}
	}
	
	// Update ik goals from pose overlay data (pure copy)
	if (!Settings.bDryRun || !Settings.bDebugDraw)
	{
		// Update overlay target pins
		TargetPoseOverlay.ApplyOverlayTranslation(PendingBodyFloorDelta, TargetPelvisSubtree);
		// Apply op-blended pelvic pushout nudge to pelvic subtree
		if (TargetPelvisBoneIndex != INDEX_NONE && !FMath::IsNearlyZero(PendingBodyFloorPushoutMag))
		{
			const FVector ApplyDelta = PendingBodyFloorDelta * OpBlendAlpha;
			OutTargetGlobalPose[TargetPelvisBoneIndex].AddToTranslation(ApplyDelta);
			for (TConstSetBitIterator<> It(TargetPelvisSubtree); It; ++It)
			{
				OutTargetGlobalPose[It.GetIndex()].AddToTranslation(ApplyDelta);
			}
		}
		
		// Set IK Goals from pose overlay
		UpdateIKGoalTargets(IKGoals, TargetPoseOverlay, TargetLocs);
		
		// Update delta accumulators for next frame
		// TODO: Handle invsourcescell better since it's used in so many places now
		const double InvSourceScale = (Settings.bIgnoreSourceScale) ? 1.0 / SourceScale : 1.0;
		UpdateConstraintNodeDeltas(SolverContext, SolveDeltas, IntersectDeltas, FloorResults, InvSourceScale);
		
		// Mark damping initialized after first solve/apply
		if (Settings.bSolveWithPropDamping && !bPropDampingInitialized)
		{
			// Allow runtime settings to force pins fixed
			for (int32 PinIdx = 0; PinIdx < PinBoneData.Num(); ++PinIdx)
			{
				FRelativePinBoneData& PinData = PinBoneData[PinIdx];
				const int32 NodeIdx = PinNodeFrameIndex[PinIdx];
				if (NodeIdx == INDEX_NONE)
				{
					continue;
				}
				if (NodeFrameData[NodeIdx].bIsDamped)
				{
					bPropDampingInitialized = true;
					break;
				}
			}
		}
	}

#if WITH_EDITOR
	UpdateDebugInfo(GraphData, SourceScale, InProcessor, InSourceGlobalPose, TargetPoseOverlay, SolveDeltas, ConstraintSpaces);
#endif
}

void FIKRetargetRelativeIKOp::RunAfterParent(
	FIKRetargetProcessor& InProcessor,
	const double InDeltaTime,
	const TArray<FTransform>& InSourceGlobalPose,
	TArray<FTransform>& OutTargetGlobalPose)
{
	if (!bIsInitialized || InProcessor.IsIKForcedOff())
	{
		return;
	}

	const bool bDryRun = Settings.bDryRun && Settings.bDebugDraw;
	const double OpBlendAlpha = Settings.OpBlendAlpha * UE::RelativeIK::GetEditorBlendScale();

	// Runs before pinning so pins see the final chain pose (the chain end bone and its children aren't moved)
	const bool bEnabledPoleVector = (Settings.bEnablePoleVectorPush && !bDryRun);
	if (bEnabledPoleVector && !FMath::IsNearlyZero(OpBlendAlpha))
	{
		PoleVectorPushOut(InProcessor, OutTargetGlobalPose);
	}

	if (!Settings.bApplyPostSolvePinning)
	{
		return;
	}

	const FRelativeBodyGraphData& PostSolveGraphData = (bUseBakedData) ? BakeGraphData : RuntimeGraphData;

	for (int32 PinIdx = 0; PinIdx < PinBoneData.Num(); ++PinIdx)
	{
		FRelativePinBoneData& PinData = PinBoneData[PinIdx];
		int32 TargetBoneIdx = PinData.TargetBoneIndex;
		if (TargetBoneIdx == INDEX_NONE)
		{
			continue;
		}

		const int32 NodeIdx = (PinNodeFrameIndex.IsValidIndex(PinIdx)) ? PinNodeFrameIndex[PinIdx] : INDEX_NONE;
		int32 TargetIdx = NodeTargetContainer.FindTargetIndex(NodeIdx);

		const FTransform OverlayTfm = TargetPoseOverlay[TargetBoneIdx];

		const FVector SourcePinScale = FVector(SourcePinScales[PinIdx]);

		// A force-global prop bone always copies the source's global position for its pin,
		// regardless of the configured TranslationMode. Swap in/out on PinData directly to avoid
		// copying the whole (FTransform-heavy) struct just to override one enum.
		const EPinBoneTranslationMode SavedTranslationMode = PinData.TranslationMode;
		if (PostSolveGraphData.Nodes.IsValidIndex(NodeIdx) && PostSolveGraphData.Nodes[NodeIdx].bForceGlobal)
		{
			PinData.TranslationMode = EPinBoneTranslationMode::CopyGlobalPosition;
		}
		FTransform PinTfm = ComputePinBoneTransform(PinData, SourcePinScale, InProcessor, InSourceGlobalPose, OutTargetGlobalPose);
		PinData.TranslationMode = SavedTranslationMode;
		
		const bool bPinTarget = (TargetIdx != INDEX_NONE);
		
		// TODO: Do we want to use forced-fixed this way?
		if ((!bDryRun && bPinTarget) || (PinData.bIsForceFixed && NodeIdx != INDEX_NONE))
		{
			// Solve result (offset, accumulators, scale) is in the overlay
			const FVector BlendPos = FMath::Lerp(PinTfm.GetLocation(), OverlayTfm.GetLocation(), OpBlendAlpha);
			const double BlendScale = FMath::Lerp(PinTfm.GetScale3D().X, OverlayTfm.GetScale3D().X, OpBlendAlpha);
			PinTfm.SetLocation(BlendPos);
			PinTfm.SetScale3D(FVector(BlendScale));
		}
		// else if (!bDryRun && !bUseBakedData)
		// {
		// 	const FVector PinOffset = SourceRootRefDelta.RotateVector(PinData.RuntimeOffsetAdjust);
		// 	const FVector BlendOffsetPos = FMath::Lerp(PinTfm.GetLocation(), PinTfm.GetLocation() + PinOffset, Settings.OpBlendAlpha);
		// 	PinTfm.SetLocation(BlendOffsetPos)
		// }
		OutTargetGlobalPose[TargetBoneIdx] = PinTfm;
	}
}

void FIKRetargetRelativeIKOp::AnimGraphPreUpdateMainThread(USkeletalMeshComponent& SourceMeshComponent, USkeletalMeshComponent& TargetMeshComponent)
{
	bValidBakeData = false;
	// TODO: See if we should disable preupdate calls at the processor level?
	if (!IsEnabled() || !bIsInitialized)
	{
		return;
	}
	
	const FTransform CompTfm = SourceMeshComponent.GetComponentTransform();
	UpdateFloorData(CompTfm);
	
	if (Settings.bUseNotifyAnnotations)
	{
		CacheNotifyData.AnimGraphPreUpdate(SourceMeshComponent, TargetMeshComponent);
	}
	else
	{
		bValidBakeData = FRelativeBodyAttribDataLoader::LoadAttribData(BakeGraphData, BakeFrameData, 0, SourceMeshComponent, AnnotationCache);
	}
	
#if WITH_EDITOR
	// Feed editor-only debug-attach preview components into their matching pin
	HookupDebugAttachComponents(TargetMeshComponent);
#endif

	// TODO: Gate on baked data (or other things)?
	UpdateAttachPinData(SourceMeshComponent, TargetMeshComponent);
}

void FIKRetargetRelativeIKOp::OnPlaybackReset()
{
	bForceReset = true;
}


void FIKRetargetRelativeIKOp::PoleVectorPushOut(const FIKRetargetProcessor& Processor, TArray<FTransform>& OutTargetGlobalPose)
{
	if (FMath::IsNearlyZero(Settings.PoleVectorBlend))
	{
		return;
	}
	
	const FRetargetSkeleton& TargetSkel = Processor.GetSkeleton(ERetargetSourceOrTarget::Target);

	// IntersectBody -> BoneIdx lookup (IntersectBodies edits don't reinit, same as IntersectPushOut)
	TArray<int32> IntersectBodySkelIdx;
	IntersectBodySkelIdx.Reserve(Settings.IntersectBodies.Num());
	for (const FName IntersectBody : Settings.IntersectBodies)
	{
		IntersectBodySkelIdx.Add(TargetSkel.FindBoneIndexByName(IntersectBody));
	}

	TArray<TTuple<float,FTransform>>* DebugPoleTfms = nullptr;
#if WITH_EDITOR
	TArray<TTuple<float,FTransform>> LocalDebugPoleTfms;
	if (Settings.bDebugDraw)
	{
		DebugPoleTfms = &LocalDebugPoleTfms;
	}
#endif

	for (const UE::PoleVectorIntersect::FPoleVectorChainCache& ChainCache : PoleVectorChainCaches)
	{
		const double BlendAlpha = Settings.OpBlendAlpha * UE::RelativeIK::GetEditorBlendScale() * Settings.PoleVectorBlend;
		
		ChainCache.ApplyIntersectRotation(BlendAlpha, Settings.PoleVectorSettings, TargetSkel, IntersectBodySkelIdx, TargetIntersectVolumes, Settings.PoleVectorFadeStartAngle, Settings.PoleVectorFadeEndAngle, Settings.PoleVectorStretchFadeStartRatio, Settings.PoleVectorStretchFadeEndRatio, OutTargetGlobalPose, DebugPoleTfms);
	}

#if WITH_EDITOR
	if (Settings.bDebugDraw)
	{
		FScopeLock ScopeLock(&DebugDataMutex);
		DebugDrawInfo.PoleSphereTfms = MoveTemp(LocalDebugPoleTfms);
	}
#endif
}

void FIKRetargetRelativeIKOp::InitializeBoneChainInfo(const FIKRetargetProcessor& InProcessor, const FIKRetargetRunIKRigOp* ParentRigOp)
{
	CacheBoneChains.Reset();
	
	TArray<TPair<FName, const FResolvedBoneChain*>> EffectorChainMap;
	MakeEndEffectorChainPair(EffectorChainMap, InProcessor, ParentRigOp, ERetargetSourceOrTarget::Target);
	
	// TODO: This is a reinit case from parent (need to handle appropriately)
	for (const TPair<FName, const FResolvedBoneChain*>& ChainPair : EffectorChainMap)
	{
		CacheBoneChains.Add(ChainPair.Key, ChainPair.Value);
	}
}

void FIKRetargetRelativeIKOp::InitializeSkelInfo(const FRetargetSkeleton& InSourceSkeleton, const FTargetSkeleton& InTargetSkeleton)
{
	SourceInitPose = InSourceSkeleton.RetargetPoses.FindRetargetPoseByName(InSourceSkeleton.RetargetPoses.CurrentRetargetPoseName);
	TargetInitPose = InTargetSkeleton.RetargetPoses.FindRetargetPoseByName(InTargetSkeleton.RetargetPoses.CurrentRetargetPoseName);
	
	if (!SourceInitPose || !TargetInitPose)
	{
		SourceInitPose = nullptr;
		TargetInitPose = nullptr;
	}
}


void FIKRetargetRelativeIKOp::InitializePinData(const FIKRetargetProcessor& Processor)
{
	// get skeletons we are copying from/to
	const FRetargetSkeleton& SourceSkeleton = Processor.GetSkeleton(ERetargetSourceOrTarget::Source);
	const FRetargetSkeleton& TargetSkeleton = Processor.GetSkeleton(ERetargetSourceOrTarget::Target);

	// get retarget pose of source and target
	const TArray<FTransform>& SourceRetargetRefPose = SourceSkeleton.RetargetPoses.GetGlobalRetargetPose();
	const TArray<FTransform>& TargetRetargeRefPose = TargetSkeleton.RetargetPoses.GetGlobalRetargetPose();
	
	SettingsPinIndex.Init(INDEX_NONE, Settings.PinPropBones.Num());
	PinBoneData.Reset(Settings.PinPropBones.Num());
	SourcePinScales.Reset(Settings.PinPropBones.Num());
	for (int32 SettingIdx = 0; SettingIdx < Settings.PinPropBones.Num(); ++SettingIdx)
	{
		const FPinBoneSettings& PinBoneInfo = Settings.PinPropBones[SettingIdx];
		FName SourceBoneName = PinBoneInfo.SourceBone.BoneName;
		FName TargetBoneName = ApplyBodyMap(SourceBoneName);
		if (SourceBoneName == NAME_None || TargetBoneName == NAME_None)
		{
			continue;
		}
		
		int32 PropBoneIdx = SourceSkeleton.FindBoneIndexByName(SourceBoneName);
		if (PropBoneIdx == INDEX_NONE)
		{
			continue;
		}
		
		int32 TargetBoneIdx = TargetSkeleton.FindBoneIndexByName(TargetBoneName);
		if (TargetBoneIdx == INDEX_NONE)
		{
			continue;
		}
		
		// get relevant transforms from the retarget poses
		FTransform PropBoneParentRefPoseGlobal = GetParentTransform(SourceSkeleton, PropBoneIdx, SourceRetargetRefPose);
		FTransform PropBoneRefPoseGlobal = SourceRetargetRefPose[PropBoneIdx];
		
		FTransform TargetBoneParentRefPoseGlobal = GetParentTransform(TargetSkeleton, TargetBoneIdx, TargetRetargeRefPose);
		FTransform TargetBoneRefPoseGlobal = TargetRetargeRefPose[TargetBoneIdx];
		
		FRelativePinBoneData PinData;
		PinData.TranslationMode = PinBoneInfo.TranslationMode;
		PinData.RotationMode = PinBoneInfo.RotationMode;
		PinData.ScaleMode = PinBoneInfo.ScaleMode;
		
		PinData.TargetBone = TargetBoneName;
		
		PinData.SourceBoneIndex = PropBoneIdx;
		PinData.TargetBoneIndex = TargetBoneIdx;

		PinData.AttachScale = PinBoneInfo.AttachScale;
		PinData.SourceTargetOffsetTfm = PropBoneRefPoseGlobal.GetRelativeTransform(TargetBoneRefPoseGlobal);
		PinData.SourceLocalRefTfm = PropBoneParentRefPoseGlobal.GetRelativeTransform(PropBoneRefPoseGlobal);
		PinData.TargetLocalRefTfm = TargetBoneParentRefPoseGlobal.GetRelativeTransform(TargetBoneRefPoseGlobal);
		PinData.RefRotDelta = PropBoneRefPoseGlobal.GetRotation().Inverse() * TargetBoneRefPoseGlobal.GetRotation();
		
		PinData.bIsForceFixed = PinBoneInfo.bPropIsForceFixed;
		PinData.RuntimeOffsetAdjust = PinBoneInfo.RuntimeOffsetAdjust;
		
		SettingsPinIndex[SettingIdx] = PinBoneData.Num();
		PinBoneData.Add(PinData);
		SourcePinScales.Add(1.0);
	}
	
	// PinBoneData.Shrink();
}

void FIKRetargetRelativeIKOp::InitializeRuntimeGraph(const FIKRetargetProcessor& Processor, const FIKRetargetRunIKRigOp* ParentRigOp)
{
	// This is basically irrelevant for runtime
	// TODO: We do need delta reset functionality based on some runtime thresholds or something
	RuntimeGraphData.UID = 0;
	
	const int32 GuessNumPins = PinBoneData.Num();
	const int32 GuessNumEffectors = Settings.EffectorVolumes.Num();
	const int32 NumTracking = Settings.TrackingVolumes.Num();
	
	// Clear nodes, edges, etc.
	const int32 GuessNodeNum = GuessNumPins + GuessNumEffectors + NumTracking + 1;
	const int32 GuessEdgeNum = (GuessNumEffectors+GuessNumPins)*(GuessNumEffectors + NumTracking + 1);
	
	// Convenience accessors for nodes/edges/edgenodes subarrays
	TArray<FRelativeBodyNodeData>& RelNodes = RuntimeGraphData.Nodes;
	TArray<FRelativeBodyPairData>& RelEdges = RuntimeGraphData.Edges;
	TArray<FRelativeBodyEdgeNodeData>& RelEdgeNodes = RuntimeGraphData.EdgeNodes;
	
	RelNodes.Reset(GuessNodeNum);
	RelEdges.Reset(GuessEdgeNum);
	RelEdgeNodes.Reset(2*GuessEdgeNum);
	RuntimeWeightMapping.Reset(GuessNodeNum);
	
	const FRetargetSkeleton& SourceSkeleton = Processor.GetSkeleton(ERetargetSourceOrTarget::Source);
	
	TArray<TPair<FName, const FResolvedBoneChain*>> SourceEffectorChainMap;
	MakeEndEffectorChainPair(SourceEffectorChainMap, Processor, ParentRigOp, ERetargetSourceOrTarget::Source);
	
	const int32 TrackingStartIdx = 0;
	
	// Add all tracking (non-moving relative to animation volumes)
	for (int32 TrackingIdx=0; TrackingIdx < Settings.TrackingVolumes.Num(); ++TrackingIdx)
	{
		const FRelativeNodeSettingEntry& TrackingVolume = Settings.TrackingVolumes[TrackingIdx];
		// TODO: Bit of a hack (doubled-up work), but let's us do this init independent from actual volumes init
		const FName SourceBoneName = TrackingVolume.SourceBone.BoneName;
		const FKShapeElem* ShapeElem = FRelativeBodyPhysHelpers::FindBodyShape(Settings.SourcePhysicsAssetOverride, SourceBoneName, 0);
		RelNodes.Add({
			SourceBoneName,
			(ShapeElem) ? FRelativeBodyPhysHelpers::GetPackedTransform(ShapeElem) : FTransform::Identity,
			true,
			false,
			false,
			false
		});
		
		RuntimeWeightMapping.NodeSettingsEntries.Emplace(EWeightSettings::SettingsTracking, TrackingIdx);
	}
	
	const int32 EffectorStartIdx = RelNodes.Num();
	
	// TODO: Make bone settings target-oriented and get generalized mapping/detail panels in
	// Add all effectors (moveable target nodes)
	// NOTE: In order to keep topology consistent w/ settings we always add a node regardless of whether it'll actually be a target
	for (int32 EffectorIdx=0; EffectorIdx < Settings.EffectorVolumes.Num(); ++EffectorIdx)
	{
		const FRelativeNodeSettingEntry& Effector = Settings.EffectorVolumes[EffectorIdx];
		const FName SourceBoneName = Effector.SourceBone.BoneName;
		// TODO: Should we search PinBoneData instead?
		const bool bIsAttach = Settings.PinPropBones.ContainsByPredicate([SourceBoneName](const FPinBoneSettings& Pin){return (SourceBoneName == Pin.SourceBone.BoneName);});
		if (bIsAttach)
		{
			// Skip these as we directly add them as pins later
			continue;
		}
		
		const FKShapeElem* ShapeElem = FRelativeBodyPhysHelpers::FindBodyShape(Settings.SourcePhysicsAssetOverride, SourceBoneName, 0);
		// TODO: We should probably use stable mapping and search by target effectors here
		const bool bIsGoal = SourceEffectorChainMap.ContainsByPredicate([SourceBoneName](const TPair<FName,const FResolvedBoneChain*>& MapEntry){return (MapEntry.Key == SourceBoneName);});
		RelNodes.Add({
			SourceBoneName,
			(ShapeElem) ? FRelativeBodyPhysHelpers::GetPackedTransform(ShapeElem) : FTransform::Identity,
			!bIsGoal,
			false,
			false,
			false
		});
		
		RuntimeWeightMapping.NodeSettingsEntries.Emplace(EWeightSettings::SettingsEffector, EffectorIdx);
	}
	
	const int32 PinStartIdx = RelNodes.Num();
	
	// Add all pin nodes (as effectors)
	for (int32 PinIdx=0; PinIdx < Settings.PinPropBones.Num(); ++PinIdx)
	{
		// Skip unmapped pins
		const FPinBoneSettings& PinBone = Settings.PinPropBones[PinIdx];
		if (SettingsPinIndex[PinIdx] == INDEX_NONE)
		{
			continue;
		}
		
		const FName SourceBoneName = PinBone.SourceBone.BoneName;
		RelNodes.Add({
			SourceBoneName,
			FTransform::Identity,
			false,
			true,
			false,
			false
		});
		
		RuntimeWeightMapping.NodeSettingsEntries.Emplace(EWeightSettings::SettingsPin, PinIdx);
	}
	
	const int32 NumEffectors = PinStartIdx - EffectorStartIdx;
	const int32 NumPins = RelNodes.Num() - PinStartIdx;
	
	static const FName FloorName("Floor");
	const int32 FloorNodeIdx = RelNodes.Num();
	RelNodes.Add({
		FloorName,
		FTransform::Identity,
		true,
		false,
		false,
		false
	});
	
	auto AddRelEdge = [&RelEdges, &RelEdgeNodes](int32 NodeAIdx, int32 NodeBIdx, bool bFloor = false)
		{
			ensure(NodeAIdx < 128 && NodeBIdx < 128);
			RelEdgeNodes.Add({static_cast<int8>(NodeAIdx), false});
			RelEdgeNodes.Add({static_cast<int8>(NodeBIdx), false});
			if (bFloor)
			{
				RelEdges.Add({ERelativeBodyNodeConstraintType::Normal, FVector3f::UpVector});
			}
			else
			{
				RelEdges.Add({ERelativeBodyNodeConstraintType::Full, FVector3f::ZeroVector});
			}
		};
	
	// Make valid tracking/effector and effector/effector edges
	for (int32 EffectorIdx=0; EffectorIdx < NumEffectors; ++EffectorIdx)
	{
		int32 NodeIdxA = EffectorIdx + EffectorStartIdx;
		
		const FName SourceBoneName = RelNodes[NodeIdxA].BoneName;
		const TPair<FName,const FResolvedBoneChain*>* ChainPair = SourceEffectorChainMap.FindByPredicate(
			[SourceBoneName](const TPair<FName,const FResolvedBoneChain*>& MapEntry){return (MapEntry.Key == SourceBoneName);});
		const FResolvedBoneChain* ResolvedChain = (ChainPair) ? ChainPair->Value : nullptr;
		
		for (int32 TrackingIdx=0; TrackingIdx < NumTracking; ++TrackingIdx)
		{
			// Skip (tracking-effector) edge if this effector isn't actually an attach/goal bone (for whatever reason)
			if (RelNodes[NodeIdxA].bForceFixed)
			{
				continue;
			}
			
			int32 NodeIdxB = TrackingIdx + TrackingStartIdx;
			// Skip edges for tracking bones we can't find in skel, or if they are on the end effectors chain
			FName TrackingBoneName = RelNodes[NodeIdxB].BoneName;
			int32 TrackingBoneIdx = SourceSkeleton.FindBoneIndexByName(TrackingBoneName);
			if (TrackingBoneIdx == INDEX_NONE || (ResolvedChain && ResolvedChain->BoneIndices.Contains(TrackingBoneIdx)))
			{
				continue;
			}
			
			// Add in "old bake-style ordering"
			AddRelEdge(NodeIdxB, NodeIdxA);
		}
		
		// Add a floor-edge
		AddRelEdge(NodeIdxA, FloorNodeIdx, true);
	}
	
	for (int32 EffectorIdx=0; EffectorIdx < NumEffectors; ++EffectorIdx)
	{
		int32 NodeIdxA = EffectorIdx + EffectorStartIdx;
		
		const FName SourceBoneName = RelNodes[NodeIdxA].BoneName;
		const TPair<FName,const FResolvedBoneChain*>* ChainPair = SourceEffectorChainMap.FindByPredicate(
			[SourceBoneName](const TPair<FName,const FResolvedBoneChain*>& MapEntry){return (MapEntry.Key == SourceBoneName);});
		const FResolvedBoneChain* ResolvedChain = (ChainPair) ? ChainPair->Value : nullptr;
		
		// Fix start point so we only create single-direction effector-effector edges
		for (int32 EffectorIdxB=EffectorIdx+1; EffectorIdxB < NumEffectors; ++EffectorIdxB)
		{
			int32 NodeIdxB = EffectorIdxB + EffectorStartIdx;
			// Skip if both nodes are fixed
			// TODO: Think about whether we should just skip if either node is fixed?
			if (RelNodes[NodeIdxA].bForceFixed && RelNodes[NodeIdxB].bForceFixed)
			{
				continue;
			}
			
			// Skip edges for tracking bones we can't find in skel, or if they are on the end effector's chain
			const FName OtherBoneName = RelNodes[NodeIdxB].BoneName;
			const int32 OtherBoneIdx = SourceSkeleton.FindBoneIndexByName(OtherBoneName);
			if (OtherBoneIdx == INDEX_NONE || (ResolvedChain && ResolvedChain->BoneIndices.Contains(OtherBoneIdx)))
			{
				continue;
			}
			
			// Check reverse bone chain as well since we proprly only check single direction now
			const TPair<FName,const FResolvedBoneChain*>* ChainPairB = SourceEffectorChainMap.FindByPredicate(
				[OtherBoneName](const TPair<FName,const FResolvedBoneChain*>& MapEntry){return (MapEntry.Key == OtherBoneName);});
			const FResolvedBoneChain* OtherResolvedChain = (ChainPairB) ? ChainPairB->Value : nullptr;
			const int32 SourceBoneIdx = SourceSkeleton.FindBoneIndexByName(SourceBoneName);
			if (OtherResolvedChain && OtherResolvedChain->BoneIndices.Contains(SourceBoneIdx))
			{
				continue;
			}
			
			// Add in "old bake-style ordering"
			AddRelEdge(NodeIdxA, NodeIdxB);
		}
	}
	
	// Make pin (effector) edges
	for (int32 PinIdx=0; PinIdx < NumPins; ++PinIdx)
	{
		int32 NodeIdxA = PinIdx + PinStartIdx;
		
		// Skip if this effector isn't actually an attach/goal bone (for whatever reason)
		if (RelNodes[NodeIdxA].bForceFixed)
		{
			continue;
		}
		
		const FName SourceBoneName = RelNodes[NodeIdxA].BoneName;
		for (int32 TrackingIdx=0; TrackingIdx < NumTracking; ++TrackingIdx)
		{
			int32 NodeIdxB = TrackingIdx + TrackingStartIdx;
			// Skip edges for tracking bones we can't find in skel
			// TODO: Can we do a chain (of parent) rejection, and should we?
			FName TrackingBoneName = RelNodes[NodeIdxB].BoneName;
			int32 TrackingBoneIdx = SourceSkeleton.FindBoneIndexByName(TrackingBoneName);
			if (TrackingBoneIdx == INDEX_NONE)
			{
				continue;
			}
			
			// TODO: May want to remove this, but currently keeps edgenode order same as (relik has now)
			AddRelEdge(NodeIdxA, NodeIdxB);
		}
		
		for (int32 EffectorIdx=0; EffectorIdx < NumEffectors; ++EffectorIdx)
		{
			int32 NodeIdxB = EffectorIdx + EffectorStartIdx;
			// Skip edges for tracking bones we can't find in skel
			// TODO: Can we do a chain (of parent) rejection, and should we?
			FName EffectorBoneName = RelNodes[NodeIdxB].BoneName;
			int32 EffectorBoneIdx = SourceSkeleton.FindBoneIndexByName(EffectorBoneName);
			if (EffectorBoneIdx == INDEX_NONE)
			{
				continue;
			}
			
			// TODO: May want to remove this, but currently keeps edgenode order same as (relik has now)
			AddRelEdge(NodeIdxA, NodeIdxB);
		}
		
		// TODO: Possibly add pin-pin edges?
		
		// Add a floor-edge
		AddRelEdge(NodeIdxA, FloorNodeIdx, true);
	}

	const int32 RuntimeNodesNum = RelNodes.Num();
	RuntimeNodePairToNodeEdgeMapping.Init(INDEX_NONE,RuntimeNodesNum*RuntimeNodesNum);
	for (int32 EdgeIdx=0; EdgeIdx < RuntimeGraphData.Edges.Num(); ++EdgeIdx)
	{
		const int32 EdgeNodeAIdx = 2*EdgeIdx;
		const int32 NodeAIdx = RuntimeGraphData.EdgeNodes[EdgeNodeAIdx].NodeIndex;
		
		const int32 EdgeNodeBIdx = 2*EdgeIdx+1;
		const int32 NodeBIdx = RuntimeGraphData.EdgeNodes[EdgeNodeBIdx].NodeIndex;
		
		RuntimeNodePairToNodeEdgeMapping[NodeAIdx*RuntimeNodesNum+NodeBIdx] = EdgeNodeAIdx;
		RuntimeNodePairToNodeEdgeMapping[NodeBIdx*RuntimeNodesNum+NodeAIdx] = EdgeNodeBIdx;
	}
	
	TArray<bool> VisitedEffectorEdges;
	VisitedEffectorEdges.Init(false, Settings.EffectorEffectorEdges.Num());
	TArray<int32> EffectorEdgeNodeIndex;
	EffectorEdgeNodeIndex.Init(INDEX_NONE, 2*Settings.EffectorEffectorEdges.Num());
	for (int32 EffectorEdgeIdx=0; EffectorEdgeIdx < Settings.EffectorEffectorEdges.Num(); ++EffectorEdgeIdx)
	{
		FName EffectorA = Settings.EffectorEffectorEdges[EffectorEdgeIdx].EffectorA;
		EffectorEdgeNodeIndex[2*EffectorEdgeIdx] = RelNodes.IndexOfByPredicate(
			[EffectorA](const FRelativeBodyNodeData& Node)
			{
				return Node.BoneName == EffectorA;
			});
		FName EffectorB = Settings.EffectorEffectorEdges[EffectorEdgeIdx].EffectorB;
		EffectorEdgeNodeIndex[2*EffectorEdgeIdx+1] = RelNodes.IndexOfByPredicate(
			[EffectorB](const FRelativeBodyNodeData& Node)
			{
				return Node.BoneName == EffectorB;
			});
	}
	
	for (int32 EdgeIdx=0; EdgeIdx<RelEdges.Num(); EdgeIdx++)
	{
		for (int32 EffectorEdgeIdx=0; EffectorEdgeIdx < Settings.EffectorEffectorEdges.Num(); ++EffectorEdgeIdx)
		{
			if (VisitedEffectorEdges[EffectorEdgeIdx])
			{
				continue;
			}
			
			if ((RelEdgeNodes[2*EdgeIdx].NodeIndex==EffectorEdgeNodeIndex[2*EffectorEdgeIdx] && RelEdgeNodes[2*EdgeIdx+1].NodeIndex==EffectorEdgeNodeIndex[2*EffectorEdgeIdx+1]) || (RelEdgeNodes[2*EdgeIdx+1].NodeIndex==EffectorEdgeNodeIndex[2*EffectorEdgeIdx] && RelEdgeNodes[2*EdgeIdx].NodeIndex==EffectorEdgeNodeIndex[2*EffectorEdgeIdx+1]))
			{
				RelEdges[EdgeIdx].bNeverAmplify = Settings.EffectorEffectorEdges[EffectorEdgeIdx].bNeverAmplify;
				VisitedEffectorEdges[EffectorEdgeIdx] = true;
			}
		}
	}
}

void FIKRetargetRelativeIKOp::InitializeRuntimeVolumes(const FIKRetargetProcessor& Processor)
{
	const int32 NumNodes = RuntimeGraphData.Nodes.Num();
	const int32 NumVolumes = Settings.TrackingVolumes.Num() + Settings.EffectorVolumes.Num();
	BaseSourceNodeVolumes.Reset(NumNodes, NumVolumes);
	
	for (int32 NodeIdx = 0; NodeIdx < NumNodes; ++NodeIdx)
	{
		BaseSourceNodeVolumes.AddNode();
		
		FName SourceBoneName = RuntimeGraphData.Nodes[NodeIdx].BoneName;
		FName TargetBoneName = ApplyBodyMap(SourceBoneName);
		if (SourceBoneName == NAME_None || TargetBoneName == NAME_None)
		{
			continue;
		}
		
		FRelativeBodyVolumeShape SourceBodyVolume;
		if (!FRelativeBodyVolumeHelpers::BuildVolumeFromPhysBody(SourceBodyVolume, Settings.SourcePhysicsAssetOverride, SourceBoneName, 0, true))
		{
			continue;
		}
		
		BaseSourceNodeVolumes.AddNodeElem(SourceBodyVolume);
	}
	
	// TODO: Possibly just make intersect bodies re-init and do the target setup here as well
}

void FIKRetargetRelativeIKOp::MakeEndEffectorChainPair(TArray<TPair<FName, const FResolvedBoneChain*>>& EffectorChainMap, const FIKRetargetProcessor& Processor, const FIKRetargetRunIKRigOp* ParentRigOp, ERetargetSourceOrTarget SourceOrTarget)
{
	EffectorChainMap.Reset();
	
	TArray<FName> RequiredChains = ParentRigOp->GetRequiredTargetChains();
	const FRetargeterBoneChains& RetargetBoneChains = Processor.GetBoneChains();
	
	for (FName Chain : RequiredChains)
	{
		const FResolvedBoneChain* BoneChain = RetargetBoneChains.GetResolvedBoneChainByName(Chain, SourceOrTarget, ParentRigOp->Settings.IKRigAsset);
		if (!BoneChain)
		{
			continue;
		}
		
		EffectorChainMap.Emplace(BoneChain->EndBone, BoneChain);
	}
}

void FIKRetargetRelativeIKOp::PreupdatePins(
	FPoseOverlay& OutPoseOverlay,
	const FIKRetargetProcessor& Processor,
	const TArray<FTransform>& SourcePose,
	const FQuat& RootRefDelta)
{
	const FRelativeBodyGraphData& GraphData = (bUseBakedData) ? BakeGraphData : RuntimeGraphData;

	for (int32 PinIdx = 0; PinIdx < PinBoneData.Num(); ++PinIdx)
	{
		FRelativePinBoneData& PinData = PinBoneData[PinIdx];
		const int32 NodeIdx = PinNodeFrameIndex[PinIdx];
		if (NodeIdx == INDEX_NONE)
		{
			continue;
		}
		int32 TargetBoneIdx = PinData.TargetBoneIndex;
		const FVector SourcePinScale = FVector(SourcePinScales[PinIdx]);

		// A force-global prop bone always copies the source's global position for its pin,
		// regardless of the configured TranslationMode. Swap in/out on PinData directly to avoid
		// copying the whole (FTransform-heavy) struct just to override one enum.
		const EPinBoneTranslationMode SavedTranslationMode = PinData.TranslationMode;
		if (GraphData.Nodes.IsValidIndex(NodeIdx) && GraphData.Nodes[NodeIdx].bForceGlobal)
		{
			PinData.TranslationMode = EPinBoneTranslationMode::CopyGlobalPosition;
		}
		FTransform PinTransform = ComputePinBoneTransform(PinData, SourcePinScale, Processor, SourcePose, OutPoseOverlay.GetBasePose());
		PinData.TranslationMode = SavedTranslationMode;
		// We update all pins now in preupdate pins			
		// TODO: Should we separately handle scale later (or put this in general computation)?
		if (!Settings.bDryRun)
		{
			int32 PropTargetIdx = NodeTargetContainer.FindTargetIndex(NodeIdx);
			if (PropTargetIdx != INDEX_NONE)
			{
				const double AttachScale = NodeFrameData[NodeIdx].BaseAttachScale + NodeDeltaData[NodeIdx].AccumDeltaScale;
				const FVector AttachDeltaOffset = NodeDeltaData[NodeIdx].AccumDeltaPos;
				PinTransform.AddToTranslation(AttachDeltaOffset);
				PinTransform.SetScale3D(FVector(AttachScale));
			}
			
			if (!bUseBakedData)
			{
				const FVector Offset = PinData.RuntimeOffsetAdjust;
				PinTransform.AddToTranslation(RootRefDelta.RotateVector(Offset));
			}
		}
		OutPoseOverlay.OverlayTransform(TargetBoneIdx) = PinTransform;
	}
}

void FIKRetargetRelativeIKOp::ApplyEdgeWeights(const FRelativeBodyGraphData& GraphData)
{
	const double PinConfWeight = (!bUseBakedData) ? Settings.PinBoundsConfidence : 1.0;
	for (int32 ActiveEdgeIdx : NodeTargetContainer.GetActiveEdges())
	{
		const int32 EdgeIdx = NodeTargetContainer.GetEdgeIdx(ActiveEdgeIdx);
		
		const int32 NodeIdxA = GraphData.EdgeNodes[2*EdgeIdx+0].NodeIndex;
		const int32 NodeIdxB = GraphData.EdgeNodes[2*EdgeIdx+1].NodeIndex;
		
		const int32 PinIdxA = NodePinIndex[NodeIdxA];
		const int32 PinIdxB = NodePinIndex[NodeIdxB];
		
		const bool bUseConfA = (PinIdxA != INDEX_NONE) ? PinBoneData[PinIdxA].bUsingBounds : false;
		const bool bUseConfB = (PinIdxB != INDEX_NONE) ? PinBoneData[PinIdxB].bUsingBounds : false;
		
		const double ConfidenceWeight = (bUseConfA || bUseConfB) ? PinConfWeight : 1.0;
		const double NodeWeightA = NodeFrameData[NodeIdxA].Weight;
		const double NodeWeightB = NodeFrameData[NodeIdxB].Weight;
		const double EdgeWeight = (EdgeFrameData.Num() > 0) ? EdgeFrameData[EdgeIdx].Weight : 1.0;
		
		const double WeightMultiplier = EdgeWeight * sqrt(NodeWeightA * NodeWeightB) * ConfidenceWeight;
		FrameBoneConstraints[2*ActiveEdgeIdx+0].Weight *= WeightMultiplier;
		FrameBoneConstraints[2*ActiveEdgeIdx+1].Weight *= WeightMultiplier;
	}
}

// void FIKRetargetRelativeIKOp::PreupdateTargetOverlayTransforms(FPoseOverlay& OutPoseOverlay, TArray<FIKRigGoal>& IKGoals)
// {
// 	for (int32 TargetIdx = 0; TargetIdx < NodeTargetContainer.NumTargets(); ++TargetIdx)
// 	{
// 		int32 GoalIdx = NodeTargetContainer.GetGoalIndex(TargetIdx);
// 		if (GoalIdx == INDEX_NONE)
// 		{
// 			continue;
// 		}
// 		
// 		FIKRigGoal& TargetIKGoal = IKGoals[GoalIdx];
// 		
// 		int32 TargetNodeIdx = NodeTargetContainer.GetNodeIndex(TargetIdx);
// 		int32 TargetSkelIdx = NodeFrameData[TargetNodeIdx].TargetSkelIndex;
// 		
// 		const FTransform& FKPose = OutPoseOverlay.GetBasePose()[TargetSkelIdx]; 
// 		FVector GoalLoc = FMath::Lerp(FKPose.GetLocation(), TargetIKGoal.Position, TargetIKGoal.PositionAlpha);
// 		
// 		FTransform OutTfm = OutPoseOverlay.OverlayTransform(TargetSkelIdx);
// 		OutTfm.SetLocation(GoalLoc);
// 	}
// }


const double* FIKRetargetRelativeIKOp::GetSettingsWeight(const FIKRetargetRelativeIKOpSettings& InSettings, EWeightSettings SettingsGroup, int32 SettingsIdx)
{
	switch (SettingsGroup)
	{
	case EWeightSettings::SettingsTracking:
		return (InSettings.TrackingVolumes.IsValidIndex(SettingsIdx)) ? &InSettings.TrackingVolumes[SettingsIdx].Weight : nullptr;
	case EWeightSettings::SettingsEffector:
		return (InSettings.EffectorVolumes.IsValidIndex(SettingsIdx)) ? &InSettings.EffectorVolumes[SettingsIdx].Weight : nullptr;
	case EWeightSettings::SettingsPin:
		return (InSettings.PinPropBones.IsValidIndex(SettingsIdx)) ? &InSettings.PinPropBones[SettingsIdx].Weight : nullptr;
	}
	return nullptr;
}

const double* FIKRetargetRelativeIKOp::GetNodeSettingsWeight(int32 NodeIdx)
{
	return (NodeIdx != INDEX_NONE) ? RuntimeWeightMapping.GetSettingsEntry(Settings, NodeIdx) : nullptr;
}

const double* FIKRetargetRelativeIKOp::GetSettingsPushOutWeight(const FIKRetargetRelativeIKOpSettings& InSettings, EWeightSettings SettingsGroup, int32 SettingsIdx)
{
	switch (SettingsGroup)
	{
	case EWeightSettings::SettingsTracking:
		return (InSettings.TrackingVolumes.IsValidIndex(SettingsIdx)) ? &InSettings.TrackingVolumes[SettingsIdx].PushOutWeight : nullptr;
	case EWeightSettings::SettingsEffector:
		return (InSettings.EffectorVolumes.IsValidIndex(SettingsIdx)) ? &InSettings.EffectorVolumes[SettingsIdx].PushOutWeight : nullptr;
	case EWeightSettings::SettingsPin:
		return nullptr;
	}
	return nullptr;
}

const double* FIKRetargetRelativeIKOp::GetNodePushOutWeight(int32 NodeIdx)
{
	if (NodeIdx == INDEX_NONE || !RuntimeWeightMapping.NodeSettingsEntries.IsValidIndex(NodeIdx))
	{
		return nullptr;
	}

	const auto& Entry = RuntimeWeightMapping.NodeSettingsEntries[NodeIdx];
	return (Entry.Value == INDEX_NONE) ? nullptr : GetSettingsPushOutWeight(Settings, Entry.Key, Entry.Value);
}

void FIKRetargetRelativeIKOp::SetupNodeFrameData(const FRelativeBodyGraphData& GraphData, const FIKRetargetProcessor& Processor, const TArray<FTransform>& SourcePose, const FPoseOverlay& PoseOverlay)
{
	const FRetargetSkeleton& SourceSkel = Processor.GetSkeleton(ERetargetSourceOrTarget::Source);
	const FRetargetSkeleton& TargetSkel = Processor.GetSkeleton(ERetargetSourceOrTarget::Target);

	// Use last-index + 1 for "Global" bone (currently used for Floor constraints)
	GlobalIndicatorIndex = FMath::Max(SourceSkel.BoneNames.Num(), TargetSkel.BoneNames.Num());

	const int32 NumNodes = GraphData.Nodes.Num();
	GraphFloorNodeIndex = INDEX_NONE;
	NodeFrameData.Init({}, NumNodes);

	// Also set up pin/node index maps
	PinNodeFrameIndex.Init(INDEX_NONE, PinBoneData.Num());
	NodePinIndex.SetNumUninitialized(NumNodes);
	
	BaseTargetNodeVolumes.Reset(NumNodes, NumNodes);
	
	const UPhysicsAsset* TargetPhysAsset = (Settings.IntersectPhysicsAssetOverride) ? Settings.IntersectPhysicsAssetOverride : TargetPhysicsAsset;
	const TArray<FRelativeBodyNodeData>& RuntimeNodeData = RuntimeGraphData.Nodes;
	const TArray<FRelativeBodyEdgeNodeData>& RuntimeEdgeNodeData = RuntimeGraphData.EdgeNodes;
	
	// TODO: Generalize this as base-setup or specialization for relative ops (pelvis as well)
	// Setup node runtime data
	static const FName FloorName("Floor");
	for (int32 NodeIdx=0; NodeIdx < GraphData.Nodes.Num(); ++NodeIdx)
	{
		BaseTargetNodeVolumes.AddNode();
		
		NodePinIndex[NodeIdx] = INDEX_NONE;
		// TODO: More general special (global) bone handling
		FName TargetBoneName = NAME_None;
		const bool bGlobalBone = GraphData.Nodes[NodeIdx].BoneName == FloorName;
		if (!bGlobalBone)
		{
			// TODO: If we move to hybrid graph, fix this up to direct-index match
			const FName NodeBone = GraphData.Nodes[NodeIdx].BoneName;
			const int32 RuntimeNodeIdx = (bUseBakedData) ? RuntimeNodeData.IndexOfByPredicate([NodeBone](const FRelativeBodyNodeData& Node){return Node.BoneName == NodeBone;}) : NodeIdx;
			NodeFrameData[NodeIdx].RuntimeNodeIdx = RuntimeNodeIdx;

			// Standard bone/mapping handling (get indices in source/target skel)
			FName SourceBoneName = GraphData.Nodes[NodeIdx].BoneName;
			int32 SourceBoneIdx = SourceSkel.FindBoneIndexByName(SourceBoneName);
			if (SourceBoneIdx == INDEX_NONE)
			{
				continue;
			}
			
			// TODO: Use IK chains and/or (add) FSimpleBoneMap for mapping
			TargetBoneName = ApplyBodyMap(SourceBoneName);
			int32 TargetBoneIdx = TargetSkel.FindBoneIndexByName(TargetBoneName);
			if (TargetBoneIdx == INDEX_NONE)
			{
				continue;
			}
			
			NodeFrameData[NodeIdx].SourceSkelIndex = SourceBoneIdx;
			NodeFrameData[NodeIdx].TargetSkelIndex = TargetBoneIdx;
			
			// Make per-frame node->pin mapping (INDEX_NONE if not pin)
			const int32 PinIdx = PinBoneData.IndexOfByPredicate([SourceBoneIdx](const FRelativePinBoneData& Pin){return (Pin.SourceBoneIndex == SourceBoneIdx);});
			NodePinIndex[NodeIdx] = PinIdx;
			if (PinIdx != INDEX_NONE)
			{
				// TODO: Cleanup the pin/node interface if we can
				// Need to set this up earlier so we actually can gate properly
				const FRelativePinBoneData& PinBone = PinBoneData[PinIdx];
				// Use same source/target scale for nodes
				const double SourcePinScale = (PinBone.ScaleMode == EPinBoneScaleMode::CopySourceScale) ? SourcePinScales[PinIdx] : PinBone.AttachScale;
				// Pull source/attach scale factor
				NodeFrameData[NodeIdx].BaseAttachScale = SourcePinScale;
				// Blend in the (IKR-stripped) source pin scale; exactly 1.0 at alpha 0
				NodeFrameData[NodeIdx].SourceBoneScale = FMath::Lerp(1.0, SourcePinScale, Settings.ApplySourcePinScaleInSolve);
				// Set reverse mapping for frame
				PinNodeFrameIndex[PinIdx] = NodeIdx;
			}
			else
			{
				// Need to set up effector volumes for intersection
				FRelativeBodyVolumeShape TargetBodyVolume;
				if (!GraphData.Nodes[NodeIdx].bForceFixed && FRelativeBodyVolumeHelpers::BuildVolumeFromPhysBody(TargetBodyVolume, TargetPhysAsset, TargetBoneName, 0, true))
				{
					BaseTargetNodeVolumes.AddNodeElem(TargetBodyVolume);
				}
			}
			
			// TODO: This is a lot of code, potentially make some helpers for some of these
			// Set up bone delta if valid poses
			if (SourceInitPose != nullptr)
			{
				const FQuat SourceRot = SourceInitPose->GlobalPose[SourceBoneIdx].GetRotation();
				const FQuat TargetInvRot = TargetInitPose->GlobalPose[TargetBoneIdx].GetRotation().Inverse();
				
				// Drop ref-delta on global-rotation attach bones as we don't keep ref relative pose
				const bool bPinGlobalRot = (PinIdx != INDEX_NONE) && (PinBoneData[PinIdx].RotationMode == EPinBoneRotationMode::CopyGlobalRotation); 
				const bool bValidRot = (!SourceRot.ContainsNaN() && !TargetInvRot.ContainsNaN() && !bPinGlobalRot);
				NodeFrameData[NodeIdx].TargetDeltaRot = (bValidRot) ? TargetInvRot * SourceRot : FQuat::Identity;
			}
			
			// TODO: This is now "unified" somewhat between baked/runtime, however it'd be nice to unify better (compute volumes for all setups?)
			NodeFrameData[NodeIdx].SourceOffsetTfm = GraphData.Nodes[NodeIdx].LocalOffsetTfm;
			
			// TODO: This is a bit of a hack for the runtime-case
			const FKShapeElem* ShapeElem = FRelativeBodyPhysHelpers::FindBodyShape(TargetPhysicsAsset, TargetBoneName);
			NodeFrameData[NodeIdx].TargetOffsetTfm = (ShapeElem) ? FRelativeBodyPhysHelpers::GetPackedTransform(ShapeElem) : FTransform::Identity;
			
			// Try to match runtime node entry to weight settings entry
			const double* WeightPtr = GetNodeSettingsWeight(RuntimeNodeIdx);

			// Weight default is 1 for baked (regardless of whether we find a volume)
			const double Weight = (WeightPtr != nullptr) ? *WeightPtr : 1.0;

			// Intersect push-out weight modifier, remapped the same way as Weight (defaults to 1 if node/group has none)
			const double* PushOutWeightPtr = GetNodePushOutWeight(RuntimeNodeIdx);
			NodeFrameData[NodeIdx].PushOutWeight = (PushOutWeightPtr != nullptr) ? *PushOutWeightPtr : 1.0;

			if (bUseBakedData)
			{
				// Set weight if we are using baked or have valid volume
				NodeFrameData[NodeIdx].Weight = Weight;
			}
			else
			{
				// Always passthrough weight on bake (if node found)
				const bool bValidVolume = (PinIdx != INDEX_NONE) ? (PinNodeVolumes.NodeVolumeCount(PinIdx) > 0) : (!GetSourceRuntimeVolumes(NodeIdx).IsEmpty());
				// Set weight if we are using baked or have valid volume
				NodeFrameData[NodeIdx].Weight = (bValidVolume) ? Weight : 0.0;
			}
		}
		else
		{
			// Special "global" bone, always > Source/Target skel bones length
			GraphFloorNodeIndex = NodeIdx;
			NodeFrameData[NodeIdx].SourceSkelIndex = GlobalIndicatorIndex;
			NodeFrameData[NodeIdx].TargetSkelIndex = GlobalIndicatorIndex;
			
			// We allow floor node weight to affect baked data now
			NodeFrameData[NodeIdx].Weight = Settings.GroundConstraintWeight;
		}
		NodeFrameData[NodeIdx].bIsDamped = false;
		// Use source transforms for props (not retargeted for now)
		const bool bAttachBone = GraphData.Nodes[NodeIdx].bAttachBone;
		NodeFrameData[NodeIdx].bAccumulateDelta = bAttachBone;
		if (bAttachBone)
		{
			// Use base-scale w/ small (0.01-0.1 -> 0-1 lerp) to mask low-scale "invis" props/weapons
			const double MinScaleThresh = 0.01 + UE_KINDA_SMALL_NUMBER;
			const double MaxScaleThresh = 0.1;
			const double LinearMapScale = (NodeFrameData[NodeIdx].BaseAttachScale - MinScaleThresh) / (MaxScaleThresh - MinScaleThresh);
			const double WeightModifier = FMath::Clamp(LinearMapScale, 0.0, 1.0);
			NodeFrameData[NodeIdx].Weight *= WeightModifier;
			NodeFrameData[NodeIdx].TargetOffsetTfm = NodeFrameData[NodeIdx].SourceOffsetTfm;
			NodeFrameData[NodeIdx].bIsDamped = !GraphData.Nodes[NodeIdx].bForceUndamped && Settings.bSolveWithPropDamping && (WeightModifier>=1.0);
		}
		
		// Set up resolved bone chain info for bone if it exists
		// TODO: Potentially only set this up for actual IKGoal targets
		UpdateNodeChainInfo(PoseOverlay, NodeIdx, TargetBoneName);
	}
	
	const int32 RuntimeNodesNum = RuntimeGraphData.Nodes.Num();
	
	// TODO: This is in prep for a hybrid bake/runtime graph
	// set baked/constraint type for all edges
	EdgeFrameData.Init({}, GraphData.Edges.Num());
	TArray<int32> RunTimeEdgeIdxToEdgeIdx;
	RunTimeEdgeIdxToEdgeIdx.Init(INDEX_NONE, RuntimeGraphData.Edges.Num());
	for (int32 EdgeIdx=0; EdgeIdx < GraphData.Edges.Num(); ++EdgeIdx)
	{
		const int32 EdgeNodeAIdx = 2*EdgeIdx;
		const int32 NodeAIdx = GraphData.EdgeNodes[EdgeNodeAIdx].NodeIndex;
		const FName NodeABoneName = GraphData.Nodes[NodeAIdx].BoneName;
		const int32 RuntimeNodeIdxA = (bUseBakedData) ? RuntimeNodeData.IndexOfByPredicate([NodeABoneName](const FRelativeBodyNodeData& Node){return Node.BoneName == NodeABoneName;}) : NodeAIdx;
		
		const int32 EdgeNodeBIdx = 2*EdgeIdx+1;
		const int32 NodeBIdx = GraphData.EdgeNodes[EdgeNodeBIdx].NodeIndex;
		const FName NodeBBoneName = GraphData.Nodes[NodeBIdx].BoneName;
		const int32 RuntimeNodeIdxB = (bUseBakedData) ? RuntimeNodeData.IndexOfByPredicate([NodeBBoneName](const FRelativeBodyNodeData& Node){return Node.BoneName == NodeBBoneName;}) : NodeBIdx;
		if (RuntimeNodeIdxA != INDEX_NONE && RuntimeNodeIdxB != INDEX_NONE && RuntimeNodePairToNodeEdgeMapping[RuntimeNodeIdxA*RuntimeNodesNum+RuntimeNodeIdxB] != INDEX_NONE)
		{
			int32 RuntimeEdgeIdx = RuntimeNodePairToNodeEdgeMapping[RuntimeNodeIdxA*RuntimeNodesNum+RuntimeNodeIdxB]/2;
			RunTimeEdgeIdxToEdgeIdx[RuntimeEdgeIdx] = EdgeIdx;
		}
		
		const bool bFloor = (GraphData.Nodes[NodeBIdx].BoneName == FloorName);
		const bool bFullPlant = (bFloor && Settings.bRunPlanting);
		const ERelativeBodyNodeConstraintType BaseConstraintType = EdgeFrameData[EdgeIdx].ConstraintType = GraphData.Edges[EdgeIdx].ConstraintType;

		EdgeFrameData[EdgeIdx].EdgeIdx = EdgeIdx;
		EdgeFrameData[EdgeIdx].bIsBaked = bUseBakedData;
		EdgeFrameData[EdgeIdx].ConstraintType = (bFullPlant) ? ERelativeBodyNodeConstraintType::Full : BaseConstraintType;
	}
	
	// Add all tracking (non-moving relative to animation volumes)
	for (int32 TrackingIdx=0; TrackingIdx < Settings.TrackingVolumes.Num(); ++TrackingIdx)
	{
		FRelativeNodeSettingEntry& TrackingVolume = Settings.TrackingVolumes[TrackingIdx];
		const int32 RuntimeNodeIdxA = TrackingIdx;
		
		for (int32 EdgeSettingIdx = 0; EdgeSettingIdx < TrackingVolume.NodeEdges.Num(); ++EdgeSettingIdx)
		{
			const FName NodeBBoneName = TrackingVolume.NodeEdges[EdgeSettingIdx].NodeB;
			const int32 RuntimeNodeIdxB = RuntimeNodeData.IndexOfByPredicate([NodeBBoneName](const FRelativeBodyNodeData& Node){return Node.BoneName == NodeBBoneName;});
			if (RuntimeNodeIdxB != INDEX_NONE)
			{
				int32 RuntimeEdgeIdx = RuntimeNodePairToNodeEdgeMapping[RuntimeNodeIdxA*RuntimeNodesNum+RuntimeNodeIdxB]/2;
				if (RuntimeNodePairToNodeEdgeMapping[RuntimeNodeIdxA*RuntimeNodesNum+RuntimeNodeIdxB] != INDEX_NONE && RunTimeEdgeIdxToEdgeIdx[RuntimeEdgeIdx] != INDEX_NONE)
				{
					EdgeFrameData[RunTimeEdgeIdxToEdgeIdx[RuntimeEdgeIdx]].Weight = TrackingVolume.NodeEdges[EdgeSettingIdx].Weight;
				}
			}
		}
	}
	for (int32 EffectorIdx=0; EffectorIdx < Settings.EffectorVolumes.Num(); ++EffectorIdx)
	{
		const FRelativeNodeSettingEntry& Effector = Settings.EffectorVolumes[EffectorIdx];
		const FName SourceBoneName = Effector.SourceBone.BoneName;
		const int32 RuntimeNodeIdxA = RuntimeNodeData.IndexOfByPredicate([SourceBoneName](const FRelativeBodyNodeData& Node){return Node.BoneName == SourceBoneName;});
		if (RuntimeNodeIdxA != INDEX_NONE)
		{
			for (int32 EdgeSettingIdx = 0; EdgeSettingIdx < Effector.NodeEdges.Num(); ++EdgeSettingIdx)
			{
				const FName NodeBBoneName = Effector.NodeEdges[EdgeSettingIdx].NodeB;
				const int32 RuntimeNodeIdxB = RuntimeNodeData.IndexOfByPredicate([NodeBBoneName](const FRelativeBodyNodeData& Node){return Node.BoneName == NodeBBoneName;});
				if (RuntimeNodeIdxB != INDEX_NONE)
				{
					int32 RuntimeEdgeIdx = RuntimeNodePairToNodeEdgeMapping[RuntimeNodeIdxA*RuntimeNodesNum+RuntimeNodeIdxB]/2;
					if (RuntimeNodePairToNodeEdgeMapping[RuntimeNodeIdxA*RuntimeNodesNum+RuntimeNodeIdxB] != INDEX_NONE && RunTimeEdgeIdxToEdgeIdx[RuntimeEdgeIdx] != INDEX_NONE)
					{
						EdgeFrameData[RunTimeEdgeIdxToEdgeIdx[RuntimeEdgeIdx]].Weight = Effector.NodeEdges[EdgeSettingIdx].Weight;
					}
				}
			}
		}
	}
	
	// TODO: Should init this somewhere else but this is fine for now
	TargetIntersectVolumes.Reset(Settings.IntersectBodies.Num(), Settings.IntersectBodies.Num());
	for (int32 BodyIdx=0; BodyIdx < Settings.IntersectBodies.Num(); ++BodyIdx)
	{
		TargetIntersectVolumes.AddNode();
		const FName BodyName = Settings.IntersectBodies[BodyIdx];
		
		FRelativeBodyVolumeShape BodyVolume;
		if (FRelativeBodyVolumeHelpers::BuildVolumeFromPhysBody(BodyVolume, TargetPhysAsset, BodyName, 0, true))
		{
			TargetIntersectVolumes.AddNodeElem(BodyVolume);
		}
	}
}

void FIKRetargetRelativeIKOp::SetupNodeDeltaData(const FRelativeBodyGraphData& GraphData, const TArray<FTransform>& SourcePose)
{
	// Initialize/reset delta data if sizes/hash don't match (otherwise we leave it alone to keep delta data stable)
	// TODO: Technically only need these for targets right now
	const bool bChangedGraphData = GraphUID != GraphData.UID;
	const bool bIncompatEdgeSize = GraphData.EdgeNodes.Num() != EdgeNodeDeltaData.Num();
	const bool bIncompatNodeSize = NodeFrameData.Num() != NodeDeltaData.Num();
	if (bForceReset || bIncompatEdgeSize || bIncompatNodeSize || bChangedGraphData)
	{
		GraphUID = GraphData.UID;
		NodeDeltaData.SetNumUninitialized(NodeFrameData.Num());
		for (int32 NodeIdx=0; NodeIdx < NodeFrameData.Num(); ++NodeIdx)
		{
			int32 SourceIdx = NodeFrameData[NodeIdx].SourceSkelIndex;
			const FTransform SourceTfm = (SourcePose.IsValidIndex(SourceIdx)) ? SourcePose[SourceIdx] : FTransform::Identity;
			NodeDeltaData[NodeIdx].PrevSourceLocation = SourceTfm.GetLocation();
			NodeDeltaData[NodeIdx].PrevSourceRotation = SourceTfm.GetRotation();

			int32 TargetSkelIdx = NodeFrameData[NodeIdx].TargetSkelIndex;
			const FVector ResetTargetLoc = (TargetPoseOverlay.GetBasePose().IsValidIndex(TargetSkelIdx)) ? TargetPoseOverlay[TargetSkelIdx].GetLocation() : FVector::ZeroVector;
			NodeDeltaData[NodeIdx].PrevTargetLocation = ResetTargetLoc;
			NodeDeltaData[NodeIdx].AnchorLocation = ResetTargetLoc;
			NodeDeltaData[NodeIdx].PrevIntersectDelta = FVector::ZeroVector;

			NodeDeltaData[NodeIdx].AccumDeltaPos = FVector::ZeroVector;
			NodeDeltaData[NodeIdx].AccumPushOutPos = FVector::ZeroVector;
			NodeDeltaData[NodeIdx].AccumDeltaScale = 0.0;
		}
		
		// TODO: Might prefer to reset this elsewhere
		EdgeNodeDeltaData.SetNumUninitialized(GraphData.EdgeNodes.Num());
		for (int32 EdgeNodeIdx=0; EdgeNodeIdx < GraphData.EdgeNodes.Num(); ++EdgeNodeIdx)
		{
			EdgeNodeDeltaData[EdgeNodeIdx].PairPointFilters = {};
		}
	
		bForceReset = false;
		bPropDampingInitialized = false;
	}
	
	// Force-reset scale delta accumulator (always relative to base pin scale) if not solving coupled prop scale
	// FIXME: Possibly set this up to just ignore scaling elsewhere instead?
	if (!Settings.bSolveWithPropScale)
	{
		for (int32 NodeIdx=0; NodeIdx < NodeFrameData.Num(); ++NodeIdx)
		{
			NodeDeltaData[NodeIdx].AccumDeltaScale = 0.0;
		}
	}
}

void FIKRetargetRelativeIKOp::SetupRelativeIKTargets(const FRelativeBodyGraphData& GraphData, const FIKRetargetProcessor& Processor)
{
	const FIKRigGoalContainer& GoalContainer = Processor.GetIKRigGoalContainer();
	const TArray<FIKRigGoal>& IKGoals = GoalContainer.GetGoalArray();

	const FRetargetSkeleton& TargetSkel = Processor.GetSkeleton(ERetargetSourceOrTarget::Target);

	// TODO: Generalize this as base-setup or specialization for relative ops (pelvis as well)
	// Setup node targets (Either an IK goal or a pin bone)
	// TODO: This specifically adds targets sorted by node idx which makes it (theoretically) possible to binsearch targets on node idx (profile)
	for (int32 NodeIdx=0; NodeIdx < GraphData.Nodes.Num(); ++NodeIdx)
	{
		int32 TargetBoneIdx = NodeFrameData[NodeIdx].TargetSkelIndex;
		FName TargetBoneName = (TargetSkel.BoneNames.IsValidIndex(TargetBoneIdx)) ? TargetSkel.BoneNames[TargetBoneIdx] : NAME_None;
		if (TargetBoneName == NAME_None || GraphData.Nodes[NodeIdx].bForceFixed)
		{
			continue;
		}
		
		// Don't make target if the runtime node-weight is 0 (don't bother w/ lookups either)
		if (FMath::IsNearlyZero(NodeFrameData[NodeIdx].Weight))
		{
			continue;
		}
		
		// Check if we should make this an ik goal target
		int32 IKGoalIdx = IKGoals.IndexOfByPredicate([TargetBoneName](const FIKRigGoal& Other){return Other.BoneName == TargetBoneName;});
		if (IKGoalIdx != INDEX_NONE)
		{
			NodeTargetContainer.AddTarget(NodeIdx, TargetBoneName, IKGoalIdx);
			// TODO: Setting this up only for relik targets/edges and not for relpelvic may cause some slightly incorrect behavior
			NodeFrameData[NodeIdx].bIsFixed = false;
			continue;
		}
		
		const int32 PinIdx = NodePinIndex[NodeIdx];
		if (PinIdx != INDEX_NONE)
		{
			NodeTargetContainer.AddTarget(NodeIdx, TargetBoneName, INDEX_NONE);
			NodeFrameData[NodeIdx].bIsFixed = false;
		}
	}
	
	// Link targets to actual edges
	const int32 NumEdgeNodes = GraphData.EdgeNodes.Num();
	TArray<FTargetEffectPair> EffectPairs;
	EffectPairs.Reserve(NumEdgeNodes);
	for (int32 EdgeNodeIdx=0; EdgeNodeIdx < NumEdgeNodes; ++EdgeNodeIdx)
	{
		const int32 OtherEdgeNodeIdx = EdgeNodeIdx ^ 0x01;
		
		const int32 NodeIdx = GraphData.EdgeNodes[EdgeNodeIdx].NodeIndex;
		const int32 OtherNodeIdx = GraphData.EdgeNodes[OtherEdgeNodeIdx].NodeIndex;
		
		// Don't add zero-weight nodes to target effects (should never get here for NodeIdx realistically)
		if (FMath::IsNearlyZero(NodeFrameData[NodeIdx].Weight) || FMath::IsNearlyZero(NodeFrameData[OtherNodeIdx].Weight))
		{
			continue;
		}
		
		// Don't add zero-weight edges to target effects
		int32 EdgeIdx = EdgeNodeIdx >> 1;
		if (EdgeFrameData.Num() > 0 && FMath::IsNearlyZero(EdgeFrameData[EdgeIdx].Weight))
		{
			continue;
		}
		
		int32 TargetIdx = NodeTargetContainer.FindTargetIndex(NodeIdx);
		if (TargetIdx == INDEX_NONE)
		{
			continue;
		}
		
		// Effect node for target is it's OWN index (not other index in pair)
		EffectPairs.Add({TargetIdx, EdgeNodeIdx});
	}
	
	NodeTargetContainer.AddTargetEffects(NumEdgeNodes, EffectPairs);
}

void FIKRetargetRelativeIKOp::UpdateNodeChainInfo(const FPoseOverlay& OutPoseOverlay, int32 NodeIdx, FName TargetBoneName)
{
	if (!CacheBoneChains.Contains(TargetBoneName))
	{
		return;
	}
	
	const FResolvedBoneChain* BoneChain = CacheBoneChains[TargetBoneName];

	// Compute chain length using transform list
	double ChainLength = 0.0;
	for (int32 ChainIdx = 1; ChainIdx < BoneChain->BoneIndices.Num(); ++ChainIdx)
	{
		const FVector PosA = OutPoseOverlay[BoneChain->BoneIndices[ChainIdx-1]].GetLocation();
		const FVector PosB = OutPoseOverlay[BoneChain->BoneIndices[ChainIdx]].GetLocation();
		ChainLength += FVector::Distance(PosB, PosA);
	}
	
	NodeFrameData[NodeIdx].ChainStartBoneIndex = BoneChain->BoneIndices[0];
	// TODO: Compare w/ InitialChainLength
	NodeFrameData[NodeIdx].ChainLength = ChainLength;
}

// Apply single/multibody pushout (pose overlay in/out)
void FIKRetargetRelativeIKOp::IntersectPushOut(const FRelativeBodyGraphData& GraphData, const TArray<FNodeFloorResult>& FloorResults, FPoseOverlay& OutPoseOverlay,FIKRetargetProcessor& Processor, const TArray<FTransform>& InSourceGlobalPose, const double DeltaTime)
{
	const FRetargetSkeleton& TargetSkel = Processor.GetSkeleton(ERetargetSourceOrTarget::Target);
	const UPhysicsAsset* TargetIntersectAsset = (Settings.IntersectPhysicsAssetOverride) ? Settings.IntersectPhysicsAssetOverride : TargetPhysicsAsset;
	
	// IntersectBody -> BoneIdx lookup
	TArray<int32> IntersectBodySkelIdx;
	IntersectBodySkelIdx.Reserve(Settings.IntersectBodies.Num());
	for (int32 IntersectIdx=0; IntersectIdx < Settings.IntersectBodies.Num(); ++IntersectIdx)
	{
		int32 SkelIdx = TargetSkel.FindBoneIndexByName(Settings.IntersectBodies[IntersectIdx]);
		IntersectBodySkelIdx.Add(SkelIdx);
	}
	
	// DFS vars
	TArray<int32> DfsStack;
	TArray<double> TargetAlphas;
	TArray<bool> TargetVisited;
	// Target->Glued-cluster index
	TArray<int32> TargetGlueIdx;
	// TODO: Remove if we're going to stop checking physasset body-body collision bool
	// Target->physbody index (in TargetIntersectPhyAsset)
	TArray<int32> TargetCollisionIdx;
	// Array of glued-clusters (target collections)
	TArray<TArray<int32>> GluedBodies;
	
	// Depth-first search (hard threshold on "glued bodies")
	DfsStack.Reserve(NodeTargetContainer.NumTargets());
	TargetAlphas.Init(0.0, NodeTargetContainer.NumTargets());
	TargetVisited.Init(false, NodeTargetContainer.NumTargets());
	TargetGlueIdx.Init(INDEX_NONE, NodeTargetContainer.NumTargets());
	TargetCollisionIdx.Init(INDEX_NONE, NodeTargetContainer.NumTargets());
	for (int32 TargetIdx = 0; TargetIdx < NodeTargetContainer.NumTargets(); ++TargetIdx)
	{
		int32 TargetNodeIdx = NodeTargetContainer.GetNodeIndex(TargetIdx);
		int32 TargetSkelIdx = NodeFrameData[TargetNodeIdx].TargetSkelIndex;
		FName TargetBoneName = TargetSkel.BoneNames[TargetSkelIdx];
		TargetCollisionIdx[TargetIdx] = TargetIntersectAsset->FindBodyIndex(TargetBoneName); 
		
		DfsStack.Push(TargetIdx);
		while (!DfsStack.IsEmpty())
		{
			int32 CheckTargetIdx = DfsStack.Pop();
			if (TargetVisited[CheckTargetIdx])
			{
				continue;
			}
			
			// Mark visited
			TargetVisited[CheckTargetIdx] = true;
			
			// Add new glue body if not already exists
			int32& GluedBodyIdx = TargetGlueIdx[CheckTargetIdx];
			if (GluedBodyIdx == INDEX_NONE)
			{
				GluedBodyIdx = GluedBodies.Num();
				GluedBodies.AddDefaulted();
			}
			
			// Set up new glue body in dfs search
			TArray<int32>& GluedBody = GluedBodies[GluedBodyIdx];
			GluedBody.Add(CheckTargetIdx);
			
			TArrayView<const int32> ActiveEffectIndices = NodeTargetContainer.GetEffectActiveEdgeNodes(CheckTargetIdx);
			for (int32 ActiveEdgeNodeIdx : ActiveEffectIndices)
			{
				const FSolverNodeConstraint& BoneConstraint = FrameBoneConstraints[ActiveEdgeNodeIdx];
				if (FMath::IsNearlyZero(BoneConstraint.Weight))
				{
					continue;
				}
				
				const double GlueBlendStart = Settings.GlueBlendBandwidth + Settings.GlueThreshold;
				if (BoneConstraint.SourceDist >= GlueBlendStart)
				{
					continue;
				}
				
				// Get other side of edgenode (active partner, then back to the graph edgenode)
				const int32 OtherActiveEdgeNodeIdx = NodeTargetContainer.GetOtherActiveEdgeNodeIdx(ActiveEdgeNodeIdx);
				const int32 OtherEdgeNodeIdx = NodeTargetContainer.GetEdgeNodeIdx(OtherActiveEdgeNodeIdx);
				const int32 OtherNodeIdx = GraphData.EdgeNodes[OtherEdgeNodeIdx].NodeIndex;
				const int32 OtherTargetIdx = NodeTargetContainer.FindTargetIndex(OtherNodeIdx);
				
				if (OtherTargetIdx == INDEX_NONE)
				{
					continue;
				}
				
				const double GlueDist = GlueBlendStart - BoneConstraint.SourceDist;
				const double TargetAlpha = FMath::Clamp(GlueDist / Settings.GlueBlendBandwidth, 0.0, 1.0);
				
				DfsStack.Push(OtherTargetIdx);
				TargetAlphas[CheckTargetIdx] = FMath::Max(TargetAlphas[CheckTargetIdx], TargetAlpha);
				TargetAlphas[OtherTargetIdx] = FMath::Max(TargetAlphas[OtherTargetIdx], TargetAlpha);
				TargetGlueIdx[OtherTargetIdx] = GluedBodyIdx;
			}
		}
	}
	
	// Per-glue-body: does this cluster contain a prop (attach-bone) target? Also stable-partition
	// each cluster's own targets so prop targets are processed after body targets within a cluster.
	TArray<bool> GlueBodyContainsProp;
	GlueBodyContainsProp.Init(false, GluedBodies.Num());
	for (int32 GlueBodyIdx = 0; GlueBodyIdx < GluedBodies.Num(); ++GlueBodyIdx)
	{
		TArray<int32>& GluedTargets = GluedBodies[GlueBodyIdx];

		TArray<int32> ReorderedTargets;
		ReorderedTargets.Reserve(GluedTargets.Num());
		for (int32 GlueTargetIdx : GluedTargets)
		{
			const int32 GlueTargetNodeIdx = NodeTargetContainer.GetNodeIndex(GlueTargetIdx);
			if (!GraphData.Nodes[GlueTargetNodeIdx].bAttachBone)
			{
				ReorderedTargets.Add(GlueTargetIdx);
			}
		}
		for (int32 GlueTargetIdx : GluedTargets)
		{
			const int32 GlueTargetNodeIdx = NodeTargetContainer.GetNodeIndex(GlueTargetIdx);
			if (GraphData.Nodes[GlueTargetNodeIdx].bAttachBone)
			{
				ReorderedTargets.Add(GlueTargetIdx);
				GlueBodyContainsProp[GlueBodyIdx] = true;
			}
		}
		GluedTargets = MoveTemp(ReorderedTargets);
	}

	// Stable partition: body-only clusters first, prop-containing clusters last, so prop pushout
	// is computed using this iteration's already-updated body deltas instead of last iteration's.
	TArray<int32> GluedBodiesOrder;
	GluedBodiesOrder.Reserve(GluedBodies.Num());
	for (int32 GlueBodyIdx = 0; GlueBodyIdx < GluedBodies.Num(); ++GlueBodyIdx)
	{
		if (!GlueBodyContainsProp[GlueBodyIdx])
		{
			GluedBodiesOrder.Add(GlueBodyIdx);
		}
	}
	for (int32 GlueBodyIdx = 0; GlueBodyIdx < GluedBodies.Num(); ++GlueBodyIdx)
	{
		if (GlueBodyContainsProp[GlueBodyIdx])
		{
			GluedBodiesOrder.Add(GlueBodyIdx);
		}
	}
	
	// Damped props' stored push-out (AccumPushOutPos) offsets this frame's push-out: the prop takes its own, the rest of its glue cluster
	// the cluster's stored push-out (mean over its damped props) scaled by glue alpha
	auto IsDampedProp = [this](int32 TargetIdx)
	{
		const int32 NodeIdx = NodeTargetContainer.GetNodeIndex(TargetIdx);
		return NodeFrameData[NodeIdx].bIsDamped && NodeFrameData[NodeIdx].bAccumulateDelta;
	};
	
	TArray<FVector> StoredPushOutOffsets;
	StoredPushOutOffsets.Init(FVector::ZeroVector, NodeTargetContainer.NumTargets());
	for (const TArray<int32>& GluedTargets : GluedBodies)
	{
		FVector SumStored = FVector::ZeroVector;
		int32 NumStored = 0;
		for (int32 GlueTargetIdx : GluedTargets)
		{
			if (IsDampedProp(GlueTargetIdx))
			{
				const int32 GlueTargetNodeIdx = NodeTargetContainer.GetNodeIndex(GlueTargetIdx);
				SumStored += NodeDeltaData[GlueTargetNodeIdx].AccumPushOutPos;
				++NumStored;
			}
		}
		if (NumStored == 0)
		{
			continue;
		}
		const FVector ClusterStored = SumStored / NumStored;
		for (int32 GlueTargetIdx : GluedTargets)
		{
			// Other accumulating (prop) pins keep their own accumulator: only non-prop bodies take the cluster's stored push-out
			const int32 GlueTargetNodeIdx = NodeTargetContainer.GetNodeIndex(GlueTargetIdx);
			StoredPushOutOffsets[GlueTargetIdx] = IsDampedProp(GlueTargetIdx)
				? NodeDeltaData[GlueTargetNodeIdx].AccumPushOutPos
				: (NodeFrameData[GlueTargetNodeIdx].bAccumulateDelta ? FVector::ZeroVector : TargetAlphas[GlueTargetIdx] * ClusterStored);
		}
	}
	
	// Clusters holding a damped prop while its push-out is being stored get the slower intersect dead-blend (see Run)
	DampedPropClusterTargets.Init(false, NodeTargetContainer.NumTargets());
	if (Settings.PropDampingWithPushOut > 0.0)
	{
		for (const TArray<int32>& GluedTargets : GluedBodies)
		{
			const bool bHoldsDampedProp = GluedTargets.ContainsByPredicate([this](int32 GlueTargetIdx)
				{
					const int32 GlueTargetNodeIdx = NodeTargetContainer.GetNodeIndex(GlueTargetIdx);
					return NodeFrameData[GlueTargetNodeIdx].bIsDamped;
				});
			if (bHoldsDampedProp)
			{
				for (int32 GlueTargetIdx : GluedTargets)
				{
					DampedPropClusterTargets[GlueTargetIdx] = true;
				}
			}
		}
	}
	
	const TArray<FRelativeBodyEdgeNodeData>& GraphEdgeNodes = GraphData.EdgeNodes;
	
	FTransform FloorTfm;
	FVector FloorNormal;
	bool bFloorNodeValid = GraphFloorNodeIndex!=INDEX_NONE && NodeFrameData[GraphFloorNodeIndex].Weight>0.0;
	bool bApplyPropFloorPushout = Settings.bEnablePropFloorPushout && bFloorNodeValid;
	bool bApplyBodyFloorPushout = TargetPelvisBoneIndex != INDEX_NONE && bFloorNodeValid && !FMath::IsNearlyZero(Settings.BodyFloorIntersectOffsetBlend);
	if (bApplyPropFloorPushout || bApplyBodyFloorPushout)
	{
		FQuat FloorOrient;
		FVector FloorOffset;
		GetFloorData(FloorOrient, FloorOffset);
		FloorTfm = BuildFloorTransform(FloorOrient, FloorOffset, 1.0);
		FloorNormal = FloorOrient.RotateVector(FVector::UpVector);
	}

	const float NonFloorOffsetScale = Settings.BodyPropIntersectOffsetScale;
	const float BodyOffsetBlend = NonFloorOffsetScale * Settings.BodyIntersectOffsetBlend;
	const float PropOffsetBlend = NonFloorOffsetScale * Settings.PropIntersectOffsetBlend;
	const float PropFloorOffsetBlend = Settings.PropFloorIntersectOffsetBlend;
	const float BodyFloorOffsetBlend = Settings.BodyFloorIntersectOffsetBlend;

	TArray<FVector> GluedBodyDelta;
	TArray<FVector> TargetBodyDeltas;
	GluedBodyDelta.SetNumZeroed(GluedBodies.Num());
	TargetBodyDeltas.SetNumZeroed(NodeTargetContainer.NumTargets());

	// Running total of every body-floor correction applied this call, across all glued targets and
	// IntersectPushOutIter iterations. Never written into OutPoseOverlay -- RunAfterParent (via
	// PendingBodyFloorDelta, set after the loop) is the sole place this shift lands in the output
	// pose, applied once to the whole pelvis subtree. That avoids double-counting it for goal bones
	// that are also in the subtree: their IK goal is solved floor-shift-free, then the already-solved
	// chain gets rigidly translated afterward, same as every other subtree bone.
	FVector AdjustBodyFloorDelta = FVector::ZeroVector;

	// Body poses read for push-out math (this glued target, or an IntersectBodies collision partner)
	// must reflect floor correction already accumulated earlier this call, or a later target in the
	// same pass would collide-check against a stale, pre-shift position. Applied transiently here only
	// -- see AdjustBodyFloorDelta above for why this never touches OutPoseOverlay itself.
	auto GetFloorAdjustedPose = [this, &OutPoseOverlay, &AdjustBodyFloorDelta](int32 SkelIdx) -> FTransform
	{
		FTransform Pose = OutPoseOverlay[SkelIdx];
		if (SkelIdx == TargetPelvisBoneIndex || (TargetPelvisSubtree.IsValidIndex(SkelIdx) && TargetPelvisSubtree[SkelIdx]))
		{
			Pose.AddToTranslation(AdjustBodyFloorDelta);
		}
		return Pose;
	};

	for (int32 IterCount = 0; IterCount < Settings.IntersectPushOutIter; ++IterCount)
	{
		bool bIterBodyFloorFirstAdjust = true;
		for (int32 OrderIdx=0; OrderIdx < GluedBodiesOrder.Num(); ++OrderIdx)
		{
			const int32 GlueBodyIdx = GluedBodiesOrder[OrderIdx];
			const TArray<int32>& GluedTargets = GluedBodies[GlueBodyIdx];
			
			FVector& GlueDelta = GluedBodyDelta[GlueBodyIdx];
			for (int32 GlueTargetIdx : GluedTargets)
			{
				FVector& TargetDelta = TargetBodyDeltas[GlueTargetIdx];
				
				int32 TargetNodeIdx = NodeTargetContainer.GetNodeIndex(GlueTargetIdx);
				int32 TargetSkelIdx = NodeFrameData[TargetNodeIdx].TargetSkelIndex;
				const FTransform TargetBonePose = GetFloorAdjustedPose(TargetSkelIdx);
				
				bool bAttachBone = GraphData.Nodes[TargetNodeIdx].bAttachBone;
				TConstArrayView<FRelativeBodyVolumeShape> TargetShapes = GetTargetRuntimeVolumes(TargetNodeIdx);
				
				int32 TargetCollisionBodyIdx = TargetCollisionIdx[GlueTargetIdx];
				
				const double GlueAlpha = TargetAlphas[GlueTargetIdx];
				
				const FVector StartDelta = FMath::Lerp(TargetDelta, GlueDelta, GlueAlpha);
				
				// Reduce "starting point" for this intersect by glue alpha-blend
				const FVector TargetBoneLoc = TargetBonePose.GetLocation() + StartDelta + StoredPushOutOffsets[GlueTargetIdx];
				const FTransform CollisionProxyTfm = FTransform(TargetBonePose.GetRotation(), TargetBoneLoc, TargetBonePose.GetScale3D());
				
				FVector UpdateDelta = FVector::ZeroVector;
				FVector GoalClosestPoint, TargetClosestPoint;
				if (bAttachBone) // Props
				{
					const int32 PinPropIdx = NodePinIndex[TargetNodeIdx];
					if (PinPropIdx == INDEX_NONE || !PinBoneData[PinPropIdx].bIntersectPin)
					{
						continue;
					}
					
					// Use whatever we put in the vols array in pin setup (see UpdateAttachPinData)
					TConstArrayView<FRelativeBodyVolumeShape> PinShapes = PinIntersectVolumes.GetNodeVolumes(PinPropIdx);
					const FTransform& TargetTfm = NodeFrameData[TargetNodeIdx].TargetOffsetTfm;
					// TODO: Decide whether to remove scaling here (or when making prop src/tgt tfms)
					const FTransform AttachTransform = FTransform(TargetTfm.GetRotation(), TargetTfm.GetTranslation()) * CollisionProxyTfm;
					
					const bool bBakedWithoutPA = bUseBakedData && !PinBoneData[PinPropIdx].bPhysAssetVolume;
					const bool bEnablePropBodyPush = Settings.bEnablePropCollision && !bBakedWithoutPA;
					if (bEnablePropBodyPush && !FMath::IsNearlyZero(PropOffsetBlend))
					{
						for (const FRelativeBodyVolumeShape& PinVol : PinShapes)
						{
							// TODO: Possibly run the lookup outside since we could then early-skip bodyidx->skelidx not found?
							for (int32 BodyIdx = 0; BodyIdx < Settings.IntersectBodies.Num(); ++BodyIdx)
							{
								int32 BodyPoseIdx = IntersectBodySkelIdx[BodyIdx];
								if (BodyPoseIdx == INDEX_NONE)
								{
									continue;
								}
							
								const FTransform BodyTfm = GetFloorAdjustedPose(BodyPoseIdx);
								for (const FRelativeBodyVolumeShape& BodyVol : TargetIntersectVolumes.GetNodeVolumes(BodyIdx))
								{
									const FTransform ApplyTfm = FTransform(AttachTransform.GetRotation(), AttachTransform.GetTranslation() + UpdateDelta);
								
									FVector DeltaDir;
									const double Dist = FRelativeBodyVolumeHelpers::GetClosestPointsWithDelta(GoalClosestPoint, TargetClosestPoint, DeltaDir, ApplyTfm, PinVol, BodyTfm, BodyVol);
									if (Dist > 0.0)
									{
										// TODO: This blend multiple is probably not great if iters>1
										UpdateDelta += PropOffsetBlend * Dist * DeltaDir;
									}
								}
							}
						}
					}
					
					// Prop Floor PushOut
					if (bApplyPropFloorPushout && !FMath::IsNearlyZero(PropFloorOffsetBlend))
					{
						const FTransform ApplyBoneTfm = FTransform(CollisionProxyTfm.GetRotation(), CollisionProxyTfm.GetTranslation() + UpdateDelta);
						const FNodeFloorResult& NodeFloor = FloorResults[TargetNodeIdx];
						
						const double SourceScale = Processor.GetSourceScaleFactor();
						const int32 SourceBoneIdx = NodeFrameData[TargetNodeIdx].SourceSkelIndex;
						const FTransform SourceBoneTfm = InSourceGlobalPose.IsValidIndex(SourceBoneIdx) ? InSourceGlobalPose[SourceBoneIdx] : FTransform::Identity;
						const double FloorRelativeScale = (FloorNormal*ApplyBoneTfm.GetScale3D()/SourceBoneTfm.GetScale3D()).Length();
						
						double SourceFloorDist = 0.0;
						double TargetFloorDist = 0.0;
						if (FMath::IsNearlyZero(NodeFloor.ConstraintWeight))
						{
							if (NodeFloor.LocalLowestPoint == FVector3f::ZeroVector)
							{ // If Floor node is never baked or calculated
								double DistOffset;
								FVector SurfaceA;
								FVector PlanePt;
								SourceFloorDist = FRelativeBodyVolumeHelpers::ComputeClosestFloorWeightedVolumes(DistOffset, SurfaceA, PlanePt, SourceBoneTfm, FloorTfm, PinShapes, Settings.SmoothMinK, SourceScale);
								TargetFloorDist = FRelativeBodyVolumeHelpers::ComputeClosestFloorWeightedVolumes(DistOffset, SurfaceA, PlanePt, ApplyBoneTfm, FloorTfm, PinShapes, Settings.SmoothMinK, 1.0);
							}
						}
						else
						{
							const FVector LocalLowestPoint(NodeFloor.LocalLowestPoint);
							FRelativeBodyTransform SourcePropTfm;
							FRelativeBodyTransform TargetPropTfm;
							// Match the solver's body transforms: source pin scale on the source, target pin scale (dropped from ApplyBoneTfm) on the target; both 1.0 at alpha 0
							const double SourcePropBodyScale = SourceScale * NodeFrameData[TargetNodeIdx].SourceBoneScale;
							const double TargetPropBodyScale = FMath::Lerp(1.0, CollisionProxyTfm.GetScale3D().X, Settings.ApplySourcePinScaleInSolve);
							ComputeBodyTransform(SourcePropTfm, NodeFrameData[TargetNodeIdx].SourceOffsetTfm, SourceBoneTfm, FQuat::Identity, SourcePropBodyScale);
							ComputeBodyTransform(TargetPropTfm, NodeFrameData[TargetNodeIdx].TargetOffsetTfm, ApplyBoneTfm, NodeFrameData[TargetNodeIdx].TargetDeltaRot, TargetPropBodyScale);
							FVector SourceWorldLowestPoint = ApplyBodyTransform(SourcePropTfm, LocalLowestPoint);
							FVector TargetWorldLowestPoint = ApplyBodyTransform(TargetPropTfm, LocalLowestPoint);
							
							const FVector SourcePlaneVec = FloorTfm.GetTranslation() - SourceWorldLowestPoint;
							const FVector TargetPlaneVec = FloorTfm.GetTranslation() - TargetWorldLowestPoint;
							SourceFloorDist = FVector::DotProduct(SourcePlaneVec, FloorNormal);
							TargetFloorDist = FVector::DotProduct(TargetPlaneVec, FloorNormal);
						}
						
						if (SourceFloorDist>-Settings.FloorThreshold*Settings.DistHalfPointLambda*SourceScale) // Keep on ground part
						{
							UpdateDelta += PropFloorOffsetBlend * (TargetFloorDist-SourceFloorDist*FloorRelativeScale) * FloorNormal;
						}
						else if (TargetFloorDist > 0.0) // Floor pushout part
						{
							UpdateDelta += PropFloorOffsetBlend * TargetFloorDist * FloorNormal;
						}
					}
				}
				else if (TargetShapes.Num() > 0)
				{
					const double EffectorPushOutBlend = BodyOffsetBlend * NodeFrameData[TargetNodeIdx].PushOutWeight;
					if (!FMath::IsNearlyZero(EffectorPushOutBlend))
					{
						for (const FRelativeBodyVolumeShape& TargetVol : TargetShapes)
						{
							for (int32 BodyIdx = 0; BodyIdx < Settings.IntersectBodies.Num(); ++BodyIdx)
							{
								int32 BodyPoseIdx = IntersectBodySkelIdx[BodyIdx];
								if (BodyPoseIdx == INDEX_NONE)
								{
									continue;
								}
								
								// TODO: Decide if we should re-enable collision check
								// // Check if body-target/intersect can collide
								// int32 BodyPhysIdx = TargetIntersectAsset->FindBodyIndex(BodyName);
								// if (!TargetIntersectAsset->IsCollisionEnabled(TargetCollisionBodyIdx, BodyPhysIdx))
								// {
								// 	continue;
								// }
								
								const FTransform BodyTfm = GetFloorAdjustedPose(BodyPoseIdx);

								// HACK: Accumulate delta first since this now has to run for each volume component
								FVector Delta = FVector::ZeroVector;
								const FVector StartPos = CollisionProxyTfm.GetTranslation() + UpdateDelta;
								for (const FRelativeBodyVolumeShape& BodyVol : TargetIntersectVolumes.GetNodeVolumes(BodyIdx))
								{
									const FTransform ApplyTfm = FTransform(CollisionProxyTfm.GetRotation(),  StartPos + Delta);
									
									FVector DeltaDir;
									double LocalDist = FRelativeBodyVolumeHelpers::GetClosestPointsWithDelta(GoalClosestPoint, TargetClosestPoint, DeltaDir, ApplyTfm, TargetVol, BodyTfm, BodyVol);
									if (LocalDist > 0.0)
									{
										Delta += LocalDist * DeltaDir;
									}
								}
								
								double Dist = Delta.Length();
								if (Dist > 0.0)
								{
									const FVector DeltaDir = Delta.GetSafeNormal();
									// TODO: Integrate this for pin and target verts, also try to speed lookup (maybe edge-id, similar to merge)
									if (Settings.PushOutBlendIfSourceHasCollision<1.0)
									{
										const int32 BodyNodeIdx = NodeFrameData.IndexOfByPredicate(
											[BodyPoseIdx](const FNodeTargetFrameData& FrameNode)
											{
												return (FrameNode.TargetSkelIndex == BodyPoseIdx);
											});
										const int32 EdgeIndex = (BodyNodeIdx == INDEX_NONE) ? INDEX_NONE : EdgeFrameData.IndexOfByPredicate(
												[&GraphEdgeNodes, TargetNodeIdx, BodyNodeIdx](const FEdgeTargetFrameData& EdgeFrameData)
												{
													return (GraphEdgeNodes[2*EdgeFrameData.EdgeIdx].NodeIndex==TargetNodeIdx && GraphEdgeNodes[2*EdgeFrameData.EdgeIdx+1].NodeIndex==BodyNodeIdx) ||
														   (GraphEdgeNodes[2*EdgeFrameData.EdgeIdx+1].NodeIndex==TargetNodeIdx && GraphEdgeNodes[2*EdgeFrameData.EdgeIdx].NodeIndex==BodyNodeIdx);
												});
											
										if (EdgeIndex != INDEX_NONE && EdgeFrameData[EdgeIndex].SourceCollisionDelta > 0)
										{
											// Found the edge
											FVector SourceRelativeScale = NodeFrameData[TargetNodeIdx].SourceOffsetTfm.GetScale3D()/ NodeFrameData[TargetNodeIdx].TargetOffsetTfm.GetScale3D();
											Dist = FMath::Max(0, Dist - (1.0-Settings.PushOutBlendIfSourceHasCollision)*(EdgeFrameData[EdgeIndex].SourceCollisionDelta/(SourceRelativeScale*DeltaDir).Length()));
											// Dist = Settings.PushOutBlendIfSourceHasCollision*Dist;
										}
									}
									
									UpdateDelta += EffectorPushOutBlend * Dist * DeltaDir;
								}
							}
						}
					}

					// Body-Floor PushOut: don't fold into this node's own UpdateDelta. Floor penetration
					// is a whole-body event (the ground didn't move under just this one glued target), so
					// it's tracked separately in AdjustBodyFloorDelta and applied once, later, to the
					// whole pelvis subtree (see RunAfterParent) -- not written here at all.
					if (bApplyBodyFloorPushout)
					{
						const FTransform ApplyBoneTfm = FTransform(CollisionProxyTfm.GetRotation(), CollisionProxyTfm.GetTranslation() + UpdateDelta, CollisionProxyTfm.GetScale3D());
						const FNodeFloorResult& NodeFloor = FloorResults[TargetNodeIdx];

						const double SourceScale = Processor.GetSourceScaleFactor();
						const int32 SourceBoneIdx = NodeFrameData[TargetNodeIdx].SourceSkelIndex;
						const FTransform SourceBoneTfm = InSourceGlobalPose.IsValidIndex(SourceBoneIdx) ? InSourceGlobalPose[SourceBoneIdx] : FTransform::Identity;
						const double FloorRelativeScale = (FloorNormal*ApplyBoneTfm.GetScale3D()/SourceBoneTfm.GetScale3D()).Length();

						double SourceFloorDist = 0.0;
						double TargetFloorDist = 0.0;
						if (FMath::IsNearlyZero(NodeFloor.ConstraintWeight))
						{
							if (NodeFloor.LocalLowestPoint == FVector3f::ZeroVector)
							{ // If Floor node is never baked or calculated
								double DistOffset;
								FVector SurfaceA;
								FVector PlanePt;
								TConstArrayView<FRelativeBodyVolumeShape> SourceShapes = GetSourceRuntimeVolumes(TargetNodeIdx);
								SourceFloorDist = FRelativeBodyVolumeHelpers::ComputeClosestFloorWeightedVolumes(DistOffset, SurfaceA, PlanePt, SourceBoneTfm, FloorTfm, SourceShapes, Settings.SmoothMinK, SourceScale);
								TargetFloorDist = FRelativeBodyVolumeHelpers::ComputeClosestFloorWeightedVolumes(DistOffset, SurfaceA, PlanePt, ApplyBoneTfm, FloorTfm, TargetShapes, Settings.SmoothMinK, 1.0);
							}
						}
						else
						{
							const FVector LocalLowestPoint(NodeFloor.LocalLowestPoint);
							FRelativeBodyTransform SourceBodyTfm;
							FRelativeBodyTransform TargetBodyTfm;
							const double SourceBodyScale = SourceScale * NodeFrameData[TargetNodeIdx].SourceBoneScale;
							const double TargetBodyScale = ApplyBoneTfm.GetScale3D().X;
							ComputeBodyTransform(SourceBodyTfm, NodeFrameData[TargetNodeIdx].SourceOffsetTfm, SourceBoneTfm, FQuat::Identity, SourceBodyScale);
							ComputeBodyTransform(TargetBodyTfm, NodeFrameData[TargetNodeIdx].TargetOffsetTfm, ApplyBoneTfm, NodeFrameData[TargetNodeIdx].TargetDeltaRot, TargetBodyScale);
							FVector SourceWorldLowestPoint = ApplyBodyTransform(SourceBodyTfm, LocalLowestPoint);
							FVector TargetWorldLowestPoint = ApplyBodyTransform(TargetBodyTfm, LocalLowestPoint);

							const FVector SourcePlaneVec = FloorTfm.GetTranslation() - SourceWorldLowestPoint;
							const FVector TargetPlaneVec = FloorTfm.GetTranslation() - TargetWorldLowestPoint;
							SourceFloorDist = FVector::DotProduct(SourcePlaneVec, FloorNormal);
							TargetFloorDist = FVector::DotProduct(TargetPlaneVec, FloorNormal);
						}

						FVector CandidateDelta = FVector::ZeroVector;
						if (SourceFloorDist>-Settings.FloorThreshold*Settings.DistHalfPointLambda*SourceScale) // Keep on ground part
						{
							CandidateDelta = BodyFloorOffsetBlend*NodeFrameData[TargetNodeIdx].PushOutWeight * (TargetFloorDist-SourceFloorDist*FloorRelativeScale) * FloorNormal;
						}
						else if (TargetFloorDist > 0.0) // Floor pushout part
						{
							CandidateDelta = BodyFloorOffsetBlend*NodeFrameData[TargetNodeIdx].PushOutWeight * TargetFloorDist * FloorNormal;
						}
						CandidateDelta *= Settings.IntersectOffsetScale;
						// Accumulate only -- GetFloorAdjustedPose folds this total into later push-out
						// reads transiently; it's never written into OutPoseOverlay here. RunAfterParent
						// applies the final total (PendingBodyFloorDelta, set after the loop) once, to
						// the whole pelvis subtree.
						if (bIterBodyFloorFirstAdjust || FloorNormal.Dot(CandidateDelta)>0)
						{
							AdjustBodyFloorDelta += CandidateDelta;
							bIterBodyFloorFirstAdjust = false;
						}
					}
				}
				GlueDelta += UpdateDelta;
				TargetDelta += UpdateDelta;
			}
		}
	}
	PendingBodyFloorDelta = AdjustBodyFloorDelta;
	PendingBodyFloorPushoutMag = AdjustBodyFloorDelta.Length();
	
	bool bSetGoals = !Settings.bDebugDraw || !Settings.bDryRun;
	if (bSetGoals)
	{
		for (int32 GlueBodyIdx=0; GlueBodyIdx<GluedBodies.Num(); ++GlueBodyIdx)
		{
			const TArray<int32>& GluedTargets = GluedBodies[GlueBodyIdx];
			const FVector& GlueDelta = GluedBodyDelta[GlueBodyIdx];
			for (int32 TargetIdx : GluedTargets)
			{
				const double GlueAlpha = TargetAlphas[TargetIdx];
				const FVector& TargetDelta = TargetBodyDeltas[TargetIdx];
				const FVector UpdateDelta = FMath::Lerp(TargetDelta, GlueDelta, GlueAlpha) * Settings.IntersectOffsetScale + StoredPushOutOffsets[TargetIdx];
				
				int32 NodeIdx = NodeTargetContainer.GetNodeIndex(TargetIdx);
				int32 TargetSkelIdx = NodeFrameData[NodeIdx].TargetSkelIndex;
				
				OutPoseOverlay.OverlayTransform(TargetSkelIdx).AddToTranslation(UpdateDelta);
			}
		}
		
		// Damped props store part of this frame's push-out (0.25 * PropDampingWithPushOut per 30 fps frame, for smoothness)
		if (Settings.PropDampingWithPushOut > 0.0)
		{
			const double StoreGain = DampedPushOutGain(Settings.PropDampingWithPushOut, DeltaTime);
			const double IntersectBlendAlpha = TimeStepGain(Settings.IntersectBlendRate, DeltaTime);
			for (int32 GlueBodyIdx = 0; GlueBodyIdx < GluedBodies.Num(); ++GlueBodyIdx)
			{
				const TArray<int32>& GluedTargets = GluedBodies[GlueBodyIdx];
				for (int32 PropTargetIdx : GluedTargets)
				{
					if (!IsDampedProp(PropTargetIdx))
					{
						continue;
					}
					
					// Store weight w: glue alpha of the pushed cluster members, weighted by how hard each is pushed (this prop counts 1).
					// The store adds p + (w - 1) * S (p = this frame's push-out on top of the stored S), so it settles where the cluster's
					// push without the stored offset is relieved, instead of running away on a push the prop can't relieve (a glued
					// hand pushed out of the body). w = 1 (S held) when nothing is pushed.
					double PushSum = 0.0;
					double AlphaPushSum = 0.0;
					for (int32 TargetIdx : GluedTargets)
					{
						const double Push = (TargetBodyDeltas[TargetIdx] * Settings.IntersectOffsetScale).Length();
						if (Push > 0.0)
						{
							// Other prop pins keep their own accumulator and don't follow the store: their push isn't relieved by it
							const int32 NodeIdx = NodeTargetContainer.GetNodeIndex(TargetIdx);
							const double FollowAlpha = (TargetIdx == PropTargetIdx) ? 1.0 : (NodeFrameData[NodeIdx].bAccumulateDelta ? 0.0 : TargetAlphas[TargetIdx]);
							PushSum += Push;
							AlphaPushSum += Push * FollowAlpha;
						}
					}
					const double StoreW = (PushSum > 0.01) ? AlphaPushSum / PushSum : 1.0;
					
					// Fed by the dead-blended residual push-out, like the intersect dead blend: last frame's intersect delta minus the stored
					// offset (approximately the one it carried), blended toward this frame's push-out. A raw feed would latch one-frame push spikes into the store.
					const int32 PropNodeIdx = NodeTargetContainer.GetNodeIndex(PropTargetIdx);
					FNodeTargetDeltaData& PropDeltaData = NodeDeltaData[PropNodeIdx];
					FVector& Stored = PropDeltaData.AccumPushOutPos;
					const FVector PushOut = FMath::Lerp(TargetBodyDeltas[PropTargetIdx], GluedBodyDelta[GlueBodyIdx], TargetAlphas[PropTargetIdx]) * Settings.IntersectOffsetScale;
					const FVector Feed = FMath::Lerp(PropDeltaData.PrevIntersectDelta - Stored, PushOut, IntersectBlendAlpha);
					Stored += StoreGain * (Feed + (StoreW - 1.0) * Stored);
				}
			}
		}
	}
}

void FIKRetargetRelativeIKOp::LoadTargetLocations(TArray<FVector>& OutTargetLocs, const TArray<FIKRigGoal>& IKGoals)
{
	OutTargetLocs.Reset(NodeTargetContainer.NumTargets());
	for (int32 TargetIdx=0; TargetIdx<NodeTargetContainer.NumTargets(); ++TargetIdx)
	{
		const int32 GoalIdx = NodeTargetContainer.GetGoalIndex(TargetIdx);
		const int32 NodeIdx = NodeTargetContainer.GetNodeIndex(TargetIdx);
		const int32 TargetBoneIdx = NodeFrameData[NodeIdx].TargetSkelIndex;
		FVector TargetLoc = TargetPoseOverlay[TargetBoneIdx].GetLocation();
		
		// TODO: If we enable target poseoverlay update before constraint comp then this loop can just grab pose overlay locs
		// We specifically DON'T update IK goals overlay earlier so we can read same base as from pair constraint setup (that's where deltas are from)
		// For Props, delta will be PrevPropDeltaPos + PosDelta. But since OutPoseOverlay is already overwritten with this PrevPropDeltaPos, still correct here
		
		// Blend toward goal position if it's an IK Goal
		if (GoalIdx != INDEX_NONE)
		{
			const FIKRigGoal& IKGoal = IKGoals[GoalIdx];
			// Goals should always be in comp-space now, see: 
			TargetLoc = FMath::Lerp(TargetLoc, IKGoal.Position, IKGoal.PositionAlpha);
		}
		
		OutTargetLocs.Add(TargetLoc);
	}
}

void FIKRetargetRelativeIKOp::ComputeRuntimePairData(FRelativeBodyFrameData& PairData, const FRelativeBodyGraphData& GraphData, const TArray<FTransform>& SourcePose, double SourceScale, double DeltaTime)
{
	PairData.LocalPairPts.Init(FVector3f::ZeroVector, 2*NodeTargetContainer.NumActiveEdges());
	
	FQuat FloorOrient;
	FVector FloorOffset;
	GetFloorData(FloorOrient, FloorOffset);
	// TODO: May also need to handle scale-pivot cases
	const FTransform FloorTfm = BuildFloorTransform(FloorOrient, FloorOffset, SourceScale);
	
	// Match ComputePairConstraint bIgnoreSourceScale convention
	const double ScaledDistThresh = (Settings.bIgnoreSourceScale) ? Settings.DistanceThreshold * SourceScale : Settings.DistanceThreshold;
	const double ScaledFloorThresh = (Settings.bIgnoreSourceScale) ? Settings.FloorThreshold * SourceScale : Settings.FloorThreshold;
	const double ScaledSmoothMinK = (Settings.bIgnoreSourceScale) ? Settings.SmoothMinK * SourceScale : Settings.SmoothMinK;
	
	// TODO: Figure out how to clear these in node delta data or track change to active and reset?
	// // Force-clear filters if we're skipping the edge
	// EdgeNodeDeltaData[2*EdgeIdx+0].PairPointFilters.Reset();
	// EdgeNodeDeltaData[2*EdgeIdx+1].PairPointFilters.Reset();
	// continue;
	
	static const FName FloorName("Floor");
	for (int32 ActiveEdgeIdx : NodeTargetContainer.GetActiveEdges())
	{
		const int32 EdgeIdx = NodeTargetContainer.GetEdgeIdx(ActiveEdgeIdx);

		const int32 NodeIdxA = GraphData.EdgeNodes[2*EdgeIdx+0].NodeIndex;
		const int32 NodeIdxB = GraphData.EdgeNodes[2*EdgeIdx+1].NodeIndex;

		// TODO: This is mostly encapsulated by active edges, should we bother to check here
		// Early-out on user weight (node/edge) — already resolved earlier this frame in SetupNodeFrameData.
		const double NodeWeightA = NodeFrameData[NodeIdxA].Weight;
		const double NodeWeightB = NodeFrameData[NodeIdxB].Weight;
		const double EdgeWeight = (EdgeFrameData.Num() > 0) ? EdgeFrameData[EdgeIdx].Weight : 1.0;
		if (FMath::IsNearlyZero(NodeWeightA) || FMath::IsNearlyZero(NodeWeightB) || FMath::IsNearlyZero(EdgeWeight))
		{
			// Force edge inactive to avoid invalid constraint computations
			NodeTargetContainer.DisableEdge(ActiveEdgeIdx);
			// TODO: figure out a different reset strategy for these (maybe active-only sized?)
			// Force-clear filters if we're skipping the edge
			EdgeNodeDeltaData[2*EdgeIdx+0].PairPointFilters.Reset();
			EdgeNodeDeltaData[2*EdgeIdx+1].PairPointFilters.Reset();
			continue;
		}
		
		// Graph data protocol requires floor node always be B-side 
		const bool bIsFloorConstraint = (GraphData.Nodes[NodeIdxB].BoneName == FloorName);

		const int32 SourceBoneIdxA = NodeFrameData[NodeIdxA].SourceSkelIndex;
		const int32 SourceBoneIdxB = NodeFrameData[NodeIdxB].SourceSkelIndex;
		if (SourceBoneIdxA == INDEX_NONE || SourceBoneIdxB == INDEX_NONE)
		{
			// TODO: Could also disable edge here, but should already miss all further calcs anyway
			continue;
		}

		const FTransform& SourceBoneTfmA = SourcePose.IsValidIndex(SourceBoneIdxA) ? SourcePose[SourceBoneIdxA] : FTransform::Identity;
		const FTransform& SourceBoneTfmB = SourcePose.IsValidIndex(SourceBoneIdxB) ? SourcePose[SourceBoneIdxB] : FloorTfm;
		
		const FTransform SourceBoneTfmA_Prev = FTransform(NodeDeltaData[NodeIdxA].PrevSourceRotation, NodeDeltaData[NodeIdxA].PrevSourceLocation);
		const FTransform SourceBoneTfmB_Prev = FTransform(NodeDeltaData[NodeIdxB].PrevSourceRotation, NodeDeltaData[NodeIdxB].PrevSourceLocation);
		
		// Per-node source bone scale for the body-transform round trip only (must match ComputePairConstraints)
		const double SourceBodyScaleA = SourceScale * NodeFrameData[NodeIdxA].SourceBoneScale;
		const double SourceBodyScaleB = SourceScale * NodeFrameData[NodeIdxB].SourceBoneScale;
		
		TConstArrayView<FRelativeBodyVolumeShape> VolumesA = GetSourceRuntimeVolumes(NodeIdxA);
		TConstArrayView<FRelativeBodyVolumeShape> VolumesB = GetSourceRuntimeVolumes(NodeIdxB);
		
		if (bIsFloorConstraint)
		{
			double DistOffset;
			FVector SurfaceA;
			FVector PlanePt;
			const double FloorDist = FRelativeBodyVolumeHelpers::ComputeClosestFloorWeightedVolumes(DistOffset, SurfaceA, PlanePt, SourceBoneTfmA, FloorTfm, VolumesA, ScaledSmoothMinK, SourceScale);
			if (FloorDist < -ScaledFloorThresh)
			{
				// Force edge inactive to avoid invalid constraint computations
				NodeTargetContainer.DisableEdge(ActiveEdgeIdx);
				// TODO: Add resets here if we start doing smoothing in floor edges
				continue;
			}
			
			// TODO: Do we need to add in runtime smoothing for the floor-case too?
			
			// Convert world-space surface points into body-local space — same ComputeBodyTransform/InverseBodyTransform
			// round-trip, same SourceScale, that ComputePairConstraints will use to expand these points back to world.
			FRelativeBodyTransform BodyTfmA;
			FRelativeBodyTransform BodyTfmB;
			ComputeBodyTransform(BodyTfmA, NodeFrameData[NodeIdxA].SourceOffsetTfm, SourceBoneTfmA, FQuat::Identity, SourceBodyScaleA);
			ComputeBodyTransform(BodyTfmB, NodeFrameData[NodeIdxB].SourceOffsetTfm, SourceBoneTfmB, FQuat::Identity, SourceBodyScaleB);

			PairData.LocalPairPts[2*ActiveEdgeIdx+0] = FVector3f(InverseBodyTransform(BodyTfmA, SurfaceA));
			PairData.LocalPairPts[2*ActiveEdgeIdx+1] = FVector3f(InverseBodyTransform(BodyTfmB, PlanePt));
			
			EdgeFrameData[EdgeIdx].SourceDistanceOffset = DistOffset;
			
			continue;
		}
		
		double DistOffset;
		FVector SurfaceA;
		FVector SurfaceB;
		
		// Returns -UE_BIG_NUMBER if we early-reject all volumes
		const double SignedDist = FRelativeBodyVolumeHelpers::ComputeClosestPairWeightedVolumes(DistOffset, SurfaceA, SurfaceB, SourceBoneTfmA, SourceBoneTfmB, VolumesA, VolumesB, ScaledSmoothMinK, SourceScale, ScaledDistThresh);
		if (SignedDist < -ScaledDistThresh)
		{
			// Force edge inactive to avoid invalid constraint computations
			NodeTargetContainer.DisableEdge(ActiveEdgeIdx);
			// Force-clear filters if we're skipping the edge
			EdgeNodeDeltaData[2*EdgeIdx+0].PairPointFilters.Reset();
			EdgeNodeDeltaData[2*EdgeIdx+1].PairPointFilters.Reset();
			
			continue;
		}
		
		// This returns the deepest pushout, so hopefully should match what intersection delta would want on target
		EdgeFrameData[EdgeIdx].SourceCollisionDelta = SignedDist;
		EdgeFrameData[EdgeIdx].SourceDistanceOffset = DistOffset;
		
		// Convert world-space surface points into body-local space — same ComputeBodyTransform/InverseBodyTransform
		// round-trip, same SourceScale, that ComputePairConstraints will use to expand these points back to world.
		FRelativeBodyTransform BodyTfmA, BodyTfmB;
		ComputeBodyTransform(BodyTfmA, NodeFrameData[NodeIdxA].SourceOffsetTfm, SourceBoneTfmA, FQuat::Identity, SourceBodyScaleA);
		ComputeBodyTransform(BodyTfmB, NodeFrameData[NodeIdxB].SourceOffsetTfm, SourceBoneTfmB, FQuat::Identity, SourceBodyScaleB);
		
		FVector LocalPointA = InverseBodyTransform(BodyTfmA, SurfaceA);
		FVector LocalPointB = InverseBodyTransform(BodyTfmB, SurfaceB);
		
		// TODO: Validate smoothing, and look more into tuning/handling this
		if (Settings.bApplyAdaptiveRuntimeConstraintSmoothing)
		{
			FRelativeBodyTransform BodyTfmA_Prev, BodyTfmB_Prev;
			ComputeBodyTransform(BodyTfmA_Prev, NodeFrameData[NodeIdxA].SourceOffsetTfm, SourceBoneTfmA_Prev, FQuat::Identity, SourceBodyScaleA);
			ComputeBodyTransform(BodyTfmB_Prev, NodeFrameData[NodeIdxB].SourceOffsetTfm, SourceBoneTfmB_Prev, FQuat::Identity, SourceBodyScaleB);
			
			const double InvSourceScale = (Settings.bIgnoreSourceScale) ? 1.0 / SourceScale : 1.0;
			
			const FVector PrevA = ApplyBodyTransform(BodyTfmA_Prev, LocalPointA);
			const FVector PrevB = ApplyBodyTransform(BodyTfmB_Prev, LocalPointB);
			const FVector DeltaA = SurfaceA - PrevA;
			const FVector DeltaB = SurfaceB - PrevB;
			const FVector RelativeVelB_A = (DeltaTime > UE_KINDA_SMALL_NUMBER) ? InvSourceScale * (DeltaB - DeltaA) / DeltaTime : FVector::ZeroVector;
			
			const FVector SmoothedPtA = EdgeNodeDeltaData[2*EdgeIdx+0].PairPointFilters.Update(SurfaceA, -RelativeVelB_A, DeltaTime, Settings.RuntimeConstraintSmoothSettings);
			const FVector SmoothedPtB = EdgeNodeDeltaData[2*EdgeIdx+1].PairPointFilters.Update(SurfaceB, RelativeVelB_A, DeltaTime, Settings.RuntimeConstraintSmoothSettings);
			
			LocalPointA = InverseBodyTransform(BodyTfmA, SmoothedPtA);
			LocalPointB = InverseBodyTransform(BodyTfmB, SmoothedPtB);
		}

		PairData.LocalPairPts[2*ActiveEdgeIdx+0] = FVector3f(LocalPointA);
		PairData.LocalPairPts[2*ActiveEdgeIdx+1] = FVector3f(LocalPointB);
	}
}

TConstArrayView<FRelativeBodyVolumeShape> FIKRetargetRelativeIKOp::GetSourceRuntimeVolumes(int32 NodeIdx) const
{
	if (NodePinIndex.IsValidIndex(NodeIdx) && NodePinIndex[NodeIdx] != INDEX_NONE)
	{
		return PinNodeVolumes.GetNodeVolumes(NodePinIndex[NodeIdx]);
	}

	// BaseSourceNodeVolumes is only ever built against RuntimeGraphData's node order
	// (InitializeRuntimeVolumes runs once at Initialize, not per-frame), so remap through the
	// cached bone-name-resolved RuntimeNodeIdx rather than indexing NodeIdx directly -- NodeIdx may
	// be in baked-graph order, which can differ from the runtime graph's node order/count.
	const int32 RuntimeNodeIdx = (NodeFrameData.IsValidIndex(NodeIdx)) ? NodeFrameData[NodeIdx].RuntimeNodeIdx : NodeIdx;
	return BaseSourceNodeVolumes.GetNodeVolumes(RuntimeNodeIdx);
}

TConstArrayView<FRelativeBodyVolumeShape> FIKRetargetRelativeIKOp::GetTargetRuntimeVolumes(int32 NodeIdx) const
{
	return BaseTargetNodeVolumes.GetNodeVolumes(NodeIdx);
}

// Update IK goal targets from pose overlay
void FIKRetargetRelativeIKOp::UpdateIKGoalTargets(TArray<FIKRigGoal>& OutIKGoals, const FPoseOverlay& PoseOverlay, const TArray<FVector>& TargetOriginLocs)
{
	int32 NumTargets = NodeTargetContainer.NumTargets();
	const double OpBlendAlpha = Settings.OpBlendAlpha * UE::RelativeIK::GetEditorBlendScale();

	// Update Goals for targets w/ valid goal ref
	for (int32 TargetIdx = 0; TargetIdx < NumTargets; ++TargetIdx)
	{
		int32 GoalIdx = NodeTargetContainer.GetGoalIndex(TargetIdx);
		if (GoalIdx == INDEX_NONE)
		{
			continue;
		}
		
		int32 TargetNodeIdx = NodeTargetContainer.GetNodeIndex(TargetIdx);
		int32 TargetSkelIdx = NodeFrameData[TargetNodeIdx].TargetSkelIndex;
		
		// TODO: Make sure we don't make targets (for non-enabled nodes, but probably leave them in pair list?)
		const FVector OutBlendLoc = FMath::Lerp(TargetOriginLocs[TargetIdx], PoseOverlay[TargetSkelIdx].GetLocation(), OpBlendAlpha);
		FIKRigGoal& IKGoal = OutIKGoals[GoalIdx];
		IKGoal.Position = OutBlendLoc;
		IKGoal.PositionAlpha = 1.0;
		IKGoal.PositionSpace = EIKRigGoalSpace::Component;
	}
}

void FIKRetargetRelativeIKOp::UpdateAttachPinData(const USkeletalMeshComponent& SourceMeshComponent, const USkeletalMeshComponent& TargetMeshComponent)
{
	// Currently assuming at most 9 simultaneous volumes needed (across all pins)
	PinNodeVolumes.Reset(PinBoneData.Num(), 9);
	PinIntersectVolumes.Reset(PinBoneData.Num(), 9);
	for (int32 SettingsIdx = 0; SettingsIdx < SettingsPinIndex.Num(); ++SettingsIdx)
	{
		const int32 PinIdx = SettingsPinIndex[SettingsIdx];
		if (PinIdx == INDEX_NONE || !Settings.PinPropBones.IsValidIndex(SettingsIdx))
		{
			continue;
		}
		
		// This requires we hit every pinIdx in order
		PinNodeVolumes.AddNode();
		PinIntersectVolumes.AddNode();
		
		PinBoneData[PinIdx].bIntersectPin = Settings.PinPropBones[SettingsIdx].bIntersectPin;
		PinBoneData[PinIdx].bIsForceFixed = Settings.PinPropBones[SettingsIdx].bPropIsForceFixed;
		PinBoneData[PinIdx].RuntimeOffsetAdjust = Settings.PinPropBones[SettingsIdx].RuntimeOffsetAdjust;
		PinBoneData[PinIdx].TranslationMode = Settings.PinPropBones[SettingsIdx].TranslationMode;
		PinBoneData[PinIdx].RotationMode = Settings.PinPropBones[SettingsIdx].RotationMode;
		PinBoneData[PinIdx].ScaleMode = Settings.PinPropBones[SettingsIdx].ScaleMode;
		PinBoneData[PinIdx].AttachScale = Settings.PinPropBones[SettingsIdx].AttachScale;
		PinBoneData[PinIdx].bPhysAssetVolume = false;
		PinBoneData[PinIdx].bUsingBounds = false;
		
		// TODO: Also a hack to assume scales are same, but probably fine for our cases
		const FTransform SourceTfm = SourceMeshComponent.GetBoneTransform(PinBoneData[PinIdx].SourceBoneIndex, FTransform::Identity);
		SourcePinScales[PinIdx] = SourceTfm.GetScale3D()[0];
		
		USceneComponent* Component = Settings.PinPropBones[SettingsIdx].AttachedComponent;
		if (!IsValid(Component) || !Component->ShouldRender())
		{
			continue;
		}
		
		// TODO: Check if this is used, drop < 0.01-scale comps
		const FTransform& CompTfm = Component->GetComponentTransform();
		if (FMath::IsNearlyZero(CompTfm.GetScale3D().GetAbsMin(), 0.01))
		{
			continue;
		}
		
		const bool bUseStaticBounds = Settings.PinPropBones[SettingsIdx].bUseStaticBounds;
		const bool bUsePhysVolumes = Settings.PinPropBones[SettingsIdx].bUsePhysicsAssetClosestPoint;
		
		const FTransform& ParentTfm = TargetMeshComponent.GetBoneTransform(PinBoneData[PinIdx].TargetBoneIndex);
		const FTransform RelativeTfm = CompTfm.GetRelativeTransform(ParentTfm);
		
		// TODO: Clean up this code
		if (const USkeletalMeshComponent* SkelMesh = Cast<USkeletalMeshComponent>(Component))
		{
			const USkeletalMesh* SkelMeshAsset = SkelMesh->GetSkeletalMeshAsset();
			const UPhysicsAsset* BasePhysAsset = (SkelMeshAsset) ? SkelMeshAsset->GetPartial<FSkeletalMeshEngineData>().GetPhysicsAsset() : nullptr;
			const UPhysicsAsset* PhysAsset = (SkelMesh->PhysicsAssetOverride) ? SkelMesh->PhysicsAssetOverride.Get() : BasePhysAsset;
			bool bFoundShape = false;
			if (PhysAsset)
			{
				for (const USkeletalBodySetup* BodySetup : PhysAsset->SkeletalBodySetups)
				{
					const FName BoneName = BodySetup->BoneName;
					const FTransform BoneTfm = SkelMesh->GetBoneTransform(BoneName, RTS_Component);
					const FTransform BoneRelTfm = BoneTfm * RelativeTfm;
					
					for (int32 ShapeIdx = 0; ShapeIdx < BodySetup->AggGeom.GetElementCount(); ++ShapeIdx)
					{
						const FKShapeElem* Shape = BodySetup->AggGeom.GetElement(ShapeIdx);
						FRelativeBodyVolumeShape ShapeVol;
						if (!FRelativeBodyVolumeHelpers::BuildVolumeFromPhysShape(ShapeVol, Shape, false, BoneRelTfm))
						{
							continue;
						}
						
						bFoundShape = true;
						PinIntersectVolumes.AddNodeElem(ShapeVol);
						if (bUsePhysVolumes)
						{
							PinNodeVolumes.AddNodeElem(ShapeVol);
						}
					}
				}
			}
			
			PinBoneData[PinIdx].bPhysAssetVolume = bFoundShape;
			if (!bUsePhysVolumes || !bFoundShape)
			{
				const FBoxSphereBounds Bounds = (bUseStaticBounds && SkelMeshAsset) ? SkelMeshAsset->GetBounds() : Component->GetLocalBounds();
			
				const FRelativeBodyVolumeShape BoundVol{
					ERelativeBodyVolumeShapeType::Box,
					RelativeTfm.TransformPosition(Bounds.Origin),
					RelativeTfm.GetRotation(),
					Bounds.BoxExtent * RelativeTfm.GetScale3D()
				};
				
				PinBoneData[PinIdx].bUsingBounds = true;
				
				// TODO: Should we still look for extra bones?
				const double CheckVol = BoundVol.ScaleSize.X*BoundVol.ScaleSize.Y*BoundVol.ScaleSize.Z;
				if (FMath::IsNearlyZero(CheckVol))
				{
					continue;
				}
				
				PinNodeVolumes.AddNodeElem(BoundVol);
				if (!bFoundShape)
				{
					PinIntersectVolumes.AddNodeElem(BoundVol);
				}
				
				// TODO: Should we only add extra bones when not using phys asset?
				for (const FPinExtraBone& PinExtraBone : Settings.PinExtraBones)
				{
					if (!PinExtraBone.bEnabled)
					{
						continue;
					}
				
					const int32 BoneIdx = SkelMesh->GetBoneIndex(PinExtraBone.BoneName);
					if (BoneIdx == INDEX_NONE)
					{
						continue;
					}
				
				
					const FVector BonePos = SkelMesh->GetBoneLocation(PinExtraBone.BoneName, EBoneSpaces::ComponentSpace);
					const FRelativeBodyVolumeShape BoneVol{
						ERelativeBodyVolumeShapeType::Sphere,
						RelativeTfm.TransformPosition(BonePos),
						FQuat::Identity,
						FVector::OneVector
					};
				
					PinNodeVolumes.AddNodeElem(BoneVol);
				}
			}
		}
		else if (const UStaticMeshComponent* StaticMesh = Cast<UStaticMeshComponent>(Component))
		{
			bool bFoundShape = false;
			const UBodySetup* BodySetup = StaticMesh->GetPhysicsBodySetup();
			if (BodySetup)
			{
				for (int32 ShapeIdx=0; ShapeIdx < BodySetup->AggGeom.GetElementCount(); ++ShapeIdx)
				{
					const FKShapeElem* Shape = BodySetup->AggGeom.GetElement(ShapeIdx);
					FRelativeBodyVolumeShape ShapeVol;
					if (!FRelativeBodyVolumeHelpers::BuildVolumeFromPhysShape(ShapeVol, Shape, false, RelativeTfm))
					{
						continue;
					}
					
					bFoundShape = true;
					PinIntersectVolumes.AddNodeElem(ShapeVol);
					if (bUsePhysVolumes)
					{
						PinNodeVolumes.AddNodeElem(ShapeVol);
					}
				}
			}
			
			PinBoneData[PinIdx].bPhysAssetVolume = bFoundShape;
			if (!bUsePhysVolumes || !bFoundShape)
			{
				const UStaticMesh* Mesh = StaticMesh->GetStaticMesh();
				const FBoxSphereBounds Bounds = (bUseStaticBounds && Mesh) ? Mesh->GetBounds() : Component->GetLocalBounds();
			
				FRelativeBodyVolumeShape BoundVol{
					ERelativeBodyVolumeShapeType::Box,
					RelativeTfm.TransformPosition(Bounds.Origin),
					RelativeTfm.GetRotation(),
					Bounds.BoxExtent * RelativeTfm.GetScale3D()
				};
				
				const double CheckVol = BoundVol.ScaleSize.X*BoundVol.ScaleSize.Y*BoundVol.ScaleSize.Z;
				if (FMath::IsNearlyZero(CheckVol))
				{
					continue;
				}
			
				PinBoneData[PinIdx].bUsingBounds = true;
				PinNodeVolumes.AddNodeElem(BoundVol);
				if (!bFoundShape)
				{
					PinIntersectVolumes.AddNodeElem(BoundVol);
				}
			}
		}
	}
}

FName FIKRetargetRelativeIKOp::ApplyBodyMap(FName BodyName) const
{
	if (Settings.BodyMapping.IsEmpty() || !Settings.BodyMapping.Contains(BodyName))
	{
		return BodyName;
	}

	return Settings.BodyMapping[BodyName];
}

void FIKRetargetRelativeIKOp::VerifyFloorNode(const FRelativeBodyGraphData& GraphData)
{
	if (GraphFloorNodeIndex == INDEX_NONE)
	{
		return;
	}
	
	FQuat FloorOrient;
	FVector FloorOffset;
	GetFloorData(FloorOrient, FloorOffset);
	if (!VerifyFloorConstraint(FloorOrient))
	{
		NodeFrameData[GraphFloorNodeIndex].Weight = 0.0;
	}
}

void FIKRetargetRelativeIKOp::GetFloorData(FQuat& OutFloorOrient, FVector& OutFloorOffset) const
{
	OutFloorOrient = FloorOrientComp;
	OutFloorOffset = FloorOffsetComp;
}

void FIKRetargetRelativeIKOp::UpdateFloorData(const FTransform& WorldTfm)
{
	if (Settings.GroundPlaneSpace == EGroundPlaneSpace::WorldSpace)
	{
		FloorOrientComp = WorldTfm.InverseTransformRotation(Settings.GroundOrientation);
		FloorOffsetComp = WorldTfm.InverseTransformPosition(Settings.GroundOffset);
	}
	else
	{
		FloorOrientComp = Settings.GroundOrientation;
		FloorOffsetComp = Settings.GroundOffset;
	}
}

int32 FIKRetargetRelativeIKOp::FindRootBoneIndex(const FRetargetSkeleton& Skeleton, int32 PelvisBoneIdx)
{
	int32 RootBoneIdx = PelvisBoneIdx;
	int32 ParentIdx = Skeleton.GetParentIndex(RootBoneIdx);
	while (ParentIdx != INDEX_NONE)
	{
		RootBoneIdx = ParentIdx;
		ParentIdx = Skeleton.GetParentIndex(RootBoneIdx);
	}
	
	return RootBoneIdx;
}


void FIKRetargetRelativeIKOp::LoadAttribsFromNotifyCache()
{
	LoadAttribsFromNotifyData(BakeGraphData, BakeFrameData, CacheNotifyData);
}

void FIKRetargetRelativeIKOp::ResetNotifyCache()
{
	ResetCacheNotifyData(CacheNotifyData);
}


FVector FIKRetargetRelativeIKOp::GoalLocBlendCompSpace(const FIKRigGoal* Goal, const FTransform& BoneTfm) const
{
	if (!Goal->bEnabled)
	{
		return BoneTfm.GetLocation();
	}

	switch (Goal->PositionSpace)
	{
		// FIXME: Should alwasy be comp-space now
		case EIKRigGoalSpace::Additive:
		{
			return FMath::Lerp(FVector::ZeroVector, Goal->Position, Goal->PositionAlpha) + BoneTfm.GetLocation();
		}
		case EIKRigGoalSpace::Component:
		{
			return FMath::Lerp(BoneTfm.GetLocation(), Goal->Position, Goal->PositionAlpha);
		}
		case EIKRigGoalSpace::World:
		default:
		{
			// We assume no World-space goals will be set using retarget stack
		}
	}

	return BoneTfm.GetLocation();
}


void FIKRetargetRelativeIKOp::OnAddedToStack(const UIKRetargeter* InRetargetAsset, const FIKRetargetOpBase* InParentOp)
{
}

FIKRetargetOpSettingsBase* FIKRetargetRelativeIKOp::GetSettings()
{
	return &Settings;
}

const UScriptStruct* FIKRetargetRelativeIKOp::GetSettingsType() const
{
	return FIKRetargetRelativeIKOpSettings::StaticStruct();
}

const UScriptStruct* FIKRetargetRelativeIKOp::GetType() const
{
	return FIKRetargetRelativeIKOp::StaticStruct();
}

const UScriptStruct* FIKRetargetRelativeIKOp::GetParentOpType() const
{
	return FIKRetargetRunIKRigOp::StaticStruct();
}

void FIKRetargetRelativeIKOp::OnParentReinitPropertyEdited(const FIKRetargetOpBase& InParentOp, const FPropertyChangedEvent* InPropertyChangedEvent)
{
}

FIKRetargetRelativeIKOpSettings UIKRetargetRelativeIKController::GetSettings()
{
	if (!HasOpSettings(TEXT("GetSettings")))
	{
		return {};
	}
	return *reinterpret_cast<FIKRetargetRelativeIKOpSettings*>(OpSettingsToControl);
}

void UIKRetargetRelativeIKController::SetSettings(FIKRetargetRelativeIKOpSettings InSettings)
{
	if (!HasOpSettings(TEXT("SetSettings")))
	{
		return;
	}
	ApplySettings(TEXT("SetSettings"), FIKRetargetRelativeIKOpSettings::StaticStruct(), InSettings);
}

#if WITH_EDITOR

void FIKRetargetRelativeIKOp::UpdateFromAnimSequence(UAnimSequence* Sequence, float FrameTime)
{
	bValidBakeData = false;
	if (!IsEnabled() || !bIsInitialized)
	{
		return;
	}
	
	if (Settings.bUseNotifyAnnotations)
	{
		CacheNotifyData.UpdateAnimPlayhead(FrameTime);
		CacheNotifyData.UpdateAnimSeqData(Sequence);
	}
	else
	{
		bValidBakeData = FRelativeBodyAttribDataLoader::LoadAttribDataFromSequence(BakeGraphData, BakeFrameData, 0, Sequence, FrameTime);
	}
}

FCriticalSection FIKRetargetRelativeIKOp::DebugDataMutex;

void FIKRetargetRelativeIKOp::DebugDraw(
	FPrimitiveDrawInterface* InPDI,
	const FTransform& InSourceTransform,
	const FTransform& InComponentTransform,
	const double InComponentScale,
	const FIKRetargetDebugDrawState& InEditorState) const
{
	if (!Settings.bDebugDraw)
	{
		return;
	}
	
	FScopeLock ScopeLock(&DebugDataMutex);
	if (Settings.bDebugDrawBodyPairs)
	{
		// Draw Source body pairs
		DrawConstraintVerts(InPDI, InSourceTransform, 1.0, DebugDrawInfo.SourcePairVerts, false);

		// Draw target body pairs (Possibly with "full" retarget space display)
		DrawConstraintVerts(InPDI, InComponentTransform, InComponentScale, DebugDrawInfo.TargetPairVerts, false);
	}
	
	if (Settings.bDebugDrawPhysicsBodies)
	{
		// Draw body volumes
		DebugDrawBodies(InPDI, InSourceTransform, 1.0, DebugDrawInfo.SourceBodyInfo, bUseBakedData);
		DebugDrawBodies(InPDI, InComponentTransform, InComponentScale, DebugDrawInfo.TargetBodyInfo, bUseBakedData);
	}
	
	if (Settings.bDebugDrawBodyTransforms)
	{
		DebugDrawBodyCoords(InPDI, InSourceTransform, 1.0, DebugDrawInfo.SourceTfmInfo);
		DebugDrawBodyCoords(InPDI, InComponentTransform, InComponentScale,  DebugDrawInfo.TargetTfmInfo);
	}

	if (Settings.bDebugDrawRetargetVertAverages)
	{
		// Show retarget contribution average with offsets
		DrawConstraintSpaces(InPDI, InComponentTransform, InComponentScale, DebugDrawInfo.PairRetargetInfo);
	}

	if (Settings.bDebugDrawGoalContributions)
	{
		// Show IK Goals (and contribs)
		DrawSolverGoals(InPDI, InComponentTransform, InComponentScale, DebugDrawInfo.TargetGoals);
	}

	if (Settings.bEnablePoleVectorPush)
	{
		for (const TTuple<float,FTransform>& PoleSphere : DebugDrawInfo.PoleSphereTfms)
		{
			const FVector SphereLoc = InComponentTransform.TransformPosition(PoleSphere.Get<1>().GetLocation());
			DrawWireSphere(InPDI, SphereLoc, FLinearColor::Yellow, PoleSphere.Get<0>() * InComponentScale, 16, SDPG_Foreground);
		}
	}
}

void FIKRetargetRelativeIKOp::DebugDrawBodyCoords(FPrimitiveDrawInterface* InPDI, const FTransform& BaseTransform, double Scale, const TArray<FDebugBodyTfmInfo>& BodyTfms) const
{
	// Stop scale from making coords too large
	const float MaxScale = 1.0f;
	const float CoordSize = 10.0f * FMath::Min(MaxScale, static_cast<float>(Scale));
	const float CoordThickness = 0.5f * FMath::Min(MaxScale, static_cast<float>(Scale));

	for (const FDebugBodyTfmInfo& BodyTfm : BodyTfms)
	{

		FVector StartV = BaseTransform.TransformPosition(BodyTfm.Center);
		FVector CoordX = BaseTransform.TransformPosition(BodyTfm.TfmX);
		FVector CoordY = BaseTransform.TransformPosition(BodyTfm.TfmY);
		FVector CoordZ = BaseTransform.TransformPosition(BodyTfm.TfmZ);
		
		InPDI->DrawLine(StartV, CoordX, FLinearColor::Red, SDPG_Foreground, CoordThickness);
		InPDI->DrawLine(StartV, CoordY, FLinearColor::Green, SDPG_Foreground, CoordThickness);
		InPDI->DrawLine(StartV, CoordZ, FLinearColor::Blue, SDPG_Foreground, CoordThickness);
	}
}

void FIKRetargetRelativeIKOp::UpdateDebugInfo(
	const FRelativeBodyGraphData& GraphData,
	double SourceScale,
	const FIKRetargetProcessor& Processor,
	const TArray<FTransform>& SourcePose,
	const FPoseOverlay& OutPoseOverlay,
	const TArray<FRelativeConstraintSolveResult>& SolveDeltas,
	const TArray<FDebugConstraintSpace>& PairSpaces)
{
	if (!Settings.bDebugDraw)
	{
		return;
	}
	
	FScopeLock ScopeLock(&DebugDataMutex);
	
	const FRetargetSkeleton& SourceSkel = Processor.GetSkeleton(ERetargetSourceOrTarget::Source);
	const FRetargetSkeleton& TargetSkel = Processor.GetSkeleton(ERetargetSourceOrTarget::Target);
	
	// Direct copy (computed before overlay updates)
	DebugDrawInfo.PairRetargetInfo = PairSpaces;
	
	// Set up floor transforms for making constraint draw
	FQuat FloorOrient;
	FVector FloorOffset;
	GetFloorData(FloorOrient, FloorOffset);
	
	const FTransform SourceFloorTfm = BuildFloorTransform(FloorOrient, FloorOffset, SourceScale);
	const FTransform TargetFloorTfm = BuildFloorTransform(FloorOrient, FloorOffset);
	
	// TODO: Allow swapping to solve positions for debugging
	// Make solve contribution info (deltas) relative to final goal location
	BuildSolverGoalDebugInfo(
		DebugDrawInfo.TargetGoals,
		SolveDeltas,
		FrameBoneConstraints,
		NodeTargetContainer,
		NodeFrameData,
		OutPoseOverlay);
	// Make source/target constraint info from 
	BuildConstraintDebugInfo(
		DebugDrawInfo.SourcePairVerts,
		DebugDrawInfo.TargetPairVerts,
		FrameBoneConstraints,
		NodeTargetContainer,
		GraphData,
		NodeFrameData,
		SourcePose,
		OutPoseOverlay,
		Settings.DebugFullRetargetPairBones,
		SourceFloorTfm,
		TargetFloorTfm,
		bUseBakedData);

	// Debug body volume (source/target) info
	DebugDrawInfo.SourceBodyInfo.Reset(GraphData.Nodes.Num());
	DebugDrawInfo.TargetBodyInfo.Reset(GraphData.Nodes.Num());
	for (int NodeIdx = 0; NodeIdx < NodeFrameData.Num(); ++NodeIdx)
	{
		bool bIsFixed = NodeFrameData[NodeIdx].bIsFixed;
		int SourceBoneIdx = NodeFrameData[NodeIdx].SourceSkelIndex;
		int TargetBoneIdx = NodeFrameData[NodeIdx].TargetSkelIndex;
		
		if (SourceSkel.BoneNames.IsValidIndex(SourceBoneIdx))
		{
			FName SourceBone = SourceSkel.BoneNames[SourceBoneIdx];
			FName TargetBone = ApplyBodyMap(SourceBone);
			
			const FTransform& SourceTfm = NodeFrameData[NodeIdx].SourceOffsetTfm;
			const FTransform& TargetTfm = NodeFrameData[NodeIdx].TargetOffsetTfm;
			
			FRelativeBodyVolumeShape SourceShape;
			TConstArrayView<FRelativeBodyVolumeShape> Volumes;
			
			bool bResolvedShape = true;
			FVector RetargetScale = FVector::OneVector; 
			FTransform RetargetTfm = FTransform::Identity;
			if (bUseBakedData)
			{
				// Pull shape from phys asset
				RetargetVolumeTargetSourceTfm(RetargetTfm, RetargetScale, SourceTfm, TargetTfm);
				RetargetTfm.ScaleTranslation(SourceScale);
				bResolvedShape = FRelativeBodyVolumeHelpers::BuildVolumeFromPhysBody(SourceShape, Settings.TargetPhysicsAssetOverride, TargetBone, 0);
				Volumes = TConstArrayView<FRelativeBodyVolumeShape>(&SourceShape, 1);
			}
			else
			{
				Volumes = GetSourceRuntimeVolumes(NodeIdx);
			}

			if (bResolvedShape)
			{
				// Need to apply source-scale to bodies since it's directly applied to translations only in source pose
				DebugDrawInfo.SourceBodyInfo.Emplace(SourceBone, SourceScale*RetargetScale, SourcePose[SourceBoneIdx], RetargetTfm, TArray<FRelativeBodyVolumeShape>(Volumes), bIsFixed);
			}
		}

		if (TargetSkel.BoneNames.IsValidIndex(TargetBoneIdx))
		{
			FName TargetBone = TargetSkel.BoneNames[TargetBoneIdx];
			const FTransform& TargetTfm = (Settings.bDryRun) ? OutPoseOverlay.GetBasePose()[TargetBoneIdx] : OutPoseOverlay[TargetBoneIdx];
			FRelativeBodyVolumeShape TargetShape;
			
			// HACK: Just always use target phys asset since we don't kep target volumes anymore
			if (FRelativeBodyVolumeHelpers::BuildVolumeFromPhysBody(TargetShape, Settings.TargetPhysicsAssetOverride, TargetBone, 0))
			{
				TConstArrayView<FRelativeBodyVolumeShape> Volumes(&TargetShape, 1);
				DebugDrawInfo.TargetBodyInfo.Emplace(TargetBone, FVector::OneVector, TargetTfm, FTransform::Identity, TArray<FRelativeBodyVolumeShape>(Volumes), bIsFixed);
			}
			else
			{
				// Fallback for pins
				TConstArrayView<FRelativeBodyVolumeShape> Volumes = GetSourceRuntimeVolumes(NodeIdx);
				DebugDrawInfo.TargetBodyInfo.Emplace(TargetBone, FVector::OneVector, TargetTfm, FTransform::Identity, TArray<FRelativeBodyVolumeShape>(Volumes), bIsFixed);
			}
		}
	}

	// Debug transform (source/target) info
	DebugDrawInfo.SourceTfmInfo.Reset(GraphData.Nodes.Num());
	DebugDrawInfo.TargetTfmInfo.Reset(GraphData.Nodes.Num());
	for (int NodeIdx = 0; NodeIdx < NodeFrameData.Num(); ++NodeIdx)
	{
		int SourceBoneIdx = NodeFrameData[NodeIdx].SourceSkelIndex;
		int TargetBoneIdx = NodeFrameData[NodeIdx].TargetSkelIndex;

		if (SourceSkel.BoneNames.IsValidIndex(SourceBoneIdx))
		{
			FRelativeBodyTransform SourceFullTfm;
			const FNodeTargetFrameData& NodeData = NodeFrameData[NodeIdx];
			FTransform SourceBodyRot(NodeData.SourceOffsetTfm.GetRotation());
			ComputeBodyTransform(SourceFullTfm, NodeData.SourceOffsetTfm, SourcePose[SourceBoneIdx], FQuat::Identity, SourceScale);

			FVector SourceBodyCenter = ApplyBodyTransform(SourceFullTfm, FVector::ZeroVector);
			FVector SourceBodyX = ApplyBodyTransform(SourceFullTfm, SourceBodyRot.GetUnitAxis(EAxis::X));
			FVector SourceBodyY = ApplyBodyTransform(SourceFullTfm, SourceBodyRot.GetUnitAxis(EAxis::Y));
			FVector SourceBodyZ = ApplyBodyTransform(SourceFullTfm, SourceBodyRot.GetUnitAxis(EAxis::Z));
		
			DebugDrawInfo.SourceTfmInfo.Emplace(SourceBodyCenter, SourceBodyX, SourceBodyY, SourceBodyZ);
		}

		if (TargetSkel.BoneNames.IsValidIndex(TargetBoneIdx))
		{
			FRelativeBodyTransform TargetFullTfm;
			const FNodeTargetFrameData& NodeData = NodeFrameData[NodeIdx];
			FTransform SourceBodyRot(NodeData.SourceOffsetTfm.GetRotation());
			// TODO: Decide whether to show updated (or base) pose
			const FTransform& BaseTargetTfm = OutPoseOverlay.GetBasePose()[TargetBoneIdx];
			ComputeBodyTransform(TargetFullTfm, NodeData.TargetOffsetTfm, BaseTargetTfm, NodeFrameData[NodeIdx].TargetDeltaRot);

			FVector TargetBodyCenter = ApplyBodyTransform(TargetFullTfm, FVector::ZeroVector);
			FVector TargetBodyX = ApplyBodyTransform(TargetFullTfm, SourceBodyRot.GetUnitAxis(EAxis::X));
			FVector TargetBodyY = ApplyBodyTransform(TargetFullTfm, SourceBodyRot.GetUnitAxis(EAxis::Y));
			FVector TargetBodyZ = ApplyBodyTransform(TargetFullTfm, SourceBodyRot.GetUnitAxis(EAxis::Z));
		
			DebugDrawInfo.TargetTfmInfo.Emplace(TargetBodyCenter, TargetBodyX, TargetBodyY, TargetBodyZ);
		}
	}
}

void FIKRetargetRelativeIKOp::ResetDebugInfo()
{
	FScopeLock ScopeLock(&DebugDataMutex);
	
	DebugDrawInfo.SourcePairVerts.Reset();
	DebugDrawInfo.TargetPairVerts.Reset();
	
	DebugDrawInfo.SourceBodyInfo.Reset();
	DebugDrawInfo.TargetBodyInfo.Reset();

	DebugDrawInfo.SourceTfmInfo.Reset();
	DebugDrawInfo.TargetTfmInfo.Reset();
	
	DebugDrawInfo.PairRetargetInfo.Reset();
	DebugDrawInfo.TargetGoals.Reset();
	DebugDrawInfo.PoleSphereTfms.Reset();
}


// NOTE: Only move-semantics are actually valid but we impl these so full op copy-from-template works
FIKRetargetRelativeIKOp::FStrongDebugCompHandle::FStrongDebugCompHandle(const FStrongDebugCompHandle&)
{}

FIKRetargetRelativeIKOp::FStrongDebugCompHandle& FIKRetargetRelativeIKOp::FStrongDebugCompHandle::operator=(const FStrongDebugCompHandle& Other)
{
	// This should never be called w/ non-null ref
	if (this != &Other)
	{
		MeshCompPtr.Reset();
	}
	return *this;
}

FIKRetargetRelativeIKOp::FStrongDebugCompHandle::~FStrongDebugCompHandle()
{
	// Just let the object clean itself up (and maybe leak an attach) if any of these
	if (!MeshCompPtr.IsValid() || IsEngineExitRequested() || !IsInGameThread())
	{
		return;
	}
	
	USkeletalMeshComponent* MeshComp = MeshCompPtr.Get();
	if (IsValid(MeshComp))
	{
		MeshComp->DetachFromComponent(FDetachmentTransformRules::KeepRelativeTransform);
		MeshComp->UnregisterComponent();
	}
}

void FIKRetargetRelativeIKOp::SetupDebugAttachComponents()
{
	// Re-attach on the next HookupDebugAttachComponents call, since a reinit may have replaced/rebuilt some of these components
	bDebugAttachNeedsHookup = true;
	DebugAttachComponents.Reset();
	for (FPinBoneSettings& PinBone : Settings.PinPropBones)
	{
		PinBone.AttachedComponent = nullptr;
	}
}

void FIKRetargetRelativeIKOp::HookupDebugAttachComponents(USkeletalMeshComponent& TargetMeshComponent)
{
	// Initialize/attach debug components after init/reinit
	if (bDebugAttachNeedsHookup)
	{
		DebugAttachComponents.SetNum(Settings.DebugAttachMeshes.Num());
		for (int32 DebugIdx = 0; DebugIdx < Settings.DebugAttachMeshes.Num(); ++DebugIdx)
		{
			USkeletalMesh* DebugMesh = Settings.DebugAttachMeshes[DebugIdx].SkeletalMesh;
			if (!DebugMesh)
			{
				continue;
			}
			
			DebugAttachComponents[DebugIdx].MeshCompPtr.Reset(NewObject<USkeletalMeshComponent>(GetTransientPackage()));
			DebugAttachComponents[DebugIdx].MeshCompPtr->SetSkeletalMesh(DebugMesh);
		}
		
		for (int32 DebugIdx = 0; DebugIdx < DebugAttachComponents.Num(); ++DebugIdx)
		{
			USkeletalMeshComponent* DebugComponent = DebugAttachComponents[DebugIdx].MeshCompPtr.Get();
			if (!IsValid(DebugComponent))
			{
				continue;
			}

			const FDebugAttachMesh& DebugSettings = Settings.DebugAttachMeshes[DebugIdx];
			bool bAttached = DebugComponent->AttachToComponent(&TargetMeshComponent, FAttachmentTransformRules::SnapToTargetIncludingScale, DebugSettings.TargetBone.BoneName);
			if (!bAttached)
			{
				continue;
			}
			
			DebugComponent->RegisterComponentWithWorld(TargetMeshComponent.GetWorld());
			DebugComponent->SetRelativeLocationAndRotation(DebugSettings.OffsetTranslation, DebugSettings.OffsetRotation);
		}

		bDebugAttachNeedsHookup = false;
	}

	// Make sure debug components (valid or null) are hooked in to test AttachedComp code in retarget editor
	for (int32 DebugIdx = 0; DebugIdx < DebugAttachComponents.Num(); ++DebugIdx)
	{
		USkeletalMeshComponent* DebugComponent = DebugAttachComponents[DebugIdx].MeshCompPtr.Get();
		if (!Settings.DebugAttachMeshes.IsValidIndex(DebugIdx))
		{
			continue;
		}
		
		const FName TargetPinBone = Settings.DebugAttachMeshes[DebugIdx].TargetBone.BoneName;
		if (TargetPinBone == NAME_None)
		{
			continue;
		}
		
		const int32 PinSettingsIdx = Settings.PinPropBones.IndexOfByPredicate([this,TargetPinBone](const FPinBoneSettings& Pin){return (ApplyBodyMap(Pin.SourceBone.BoneName) == TargetPinBone);});
		if (PinSettingsIdx == INDEX_NONE)
		{
			continue;
		}

		Settings.PinPropBones[PinSettingsIdx].AttachedComponent = DebugComponent;
	}
}

#endif //WITH_EDITOR

#undef LOCTEXT_NAMESPACE
