// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "RelativePelvicMotionOp.h"

#include "RelativeBodyAttribDataHelper.h"
#include "RelativeBodyPhysicsHelpers.h"
#include "RelativeBodyTransform.h"
#include "RelativeBodyVolumeHelpers.h"
#include "RelativeConstraintSolver.h"
#include "RelativeIKCVars.h"
#include "RelativePinHelpers.h"
#include "IKRigDebugRendering.h"
#include "Animation/Skeleton.h"
#include "Components/SceneComponent.h"
#include "Components/SkeletalMeshComponent.h"
#include "Components/StaticMeshComponent.h"
#include "Engine/SkeletalMesh.h"
#include "SkeletalMeshEngineData.h"
#include "Engine/StaticMesh.h"
#include "PhysicsEngine/PhysicsAsset.h"
#include "PhysicsEngine/SkeletalBodySetup.h"

#include UE_INLINE_GENERATED_CPP_BY_NAME(RelativePelvicMotionOp)

#define LOCTEXT_NAMESPACE "RelativePelvicMotionOp"

// --- FIKRetargetRelativePelvicMotionOpSettings Implementations ---

const UClass* FIKRetargetRelativePelvicMotionOpSettings::GetControllerType() const
{
	return UIKRetargetRelativePelvicMotionController::StaticClass();
}

void FIKRetargetRelativePelvicMotionOpSettings::CopySettingsAtRuntime(const FIKRetargetOpSettingsBase* InSettingsToCopyFrom)
{
	static TArray<FName> PropertiesToIgnore = {};
	FIKRetargetOpBase::CopyStructProperties(
		FIKRetargetRelativePelvicMotionOpSettings::StaticStruct(),
		InSettingsToCopyFrom,
		this,
		PropertiesToIgnore);
}

#if WITH_EDITOR
USkeleton* FIKRetargetRelativePelvicMotionOpSettings::GetSkeleton(const FName InPropertyName)
{
	// TODO: This is a little misleading this will hit on ANY prop named sourcebone
	if (InPropertyName == GET_MEMBER_NAME_CHECKED(FPinBoneSettings, SourceBone))
	{
		return const_cast<USkeleton*>(SourceSkeletonAsset);
	}

	return const_cast<USkeleton*>(TargetSkeletonAsset);
}
#endif //WITH_EDITOR

// --- FIKRetargetRelativePelvicMotionOp Implementations ---

// Op public interface functions

bool FIKRetargetRelativePelvicMotionOp::Initialize(
	const FIKRetargetProcessor& InProcessor,
	const FRetargetSkeleton& InSourceSkeleton,
	const FTargetSkeleton& InTargetSkeleton,
	const FIKRetargetOpBase* InParentOp,
	FIKRigLogger& InLog)
{
	bIsInitialized = false;
	
	TargetPhysicsAsset = Settings.TargetPhysicsAssetOverride;
	if (!Settings.SourcePhysicsAssetOverride || !Settings.TargetPhysicsAssetOverride)
	{
		InLog.LogWarning( FText::Format(
		LOCTEXT("MissingPhysicsAssets", "{0}: Both Source and Target Physics Assets must be specified. "), FText::FromName(GetName())));
		return false;
	}
	
	SourcePelvisBone = InProcessor.GetPelvisBone(ERetargetSourceOrTarget::Source, ERetargetOpsToSearch::ProcessorOps);
	TargetPelvisBone = InProcessor.GetPelvisBone(ERetargetSourceOrTarget::Target, ERetargetOpsToSearch::ProcessorOps);

	SourcePelvisIndex = InSourceSkeleton.FindBoneIndexByName(SourcePelvisBone);
	TargetPelvisIndex = InTargetSkeleton.FindBoneIndexByName(TargetPelvisBone);
	if (SourcePelvisIndex == INDEX_NONE || TargetPelvisIndex == INDEX_NONE)
	{
		InLog.LogWarning(FText::Format(LOCTEXT("InvalidPelvicBone", "{0}: GetPelvisBone returned invalid pelvis check IKRig settings"), FText::FromName(GetName())));
		return false;
	}
	
	SourceRootBoneIndex = FindRootBoneIndex(InSourceSkeleton, SourcePelvisIndex);

	// Mark all bones below the target pelvis for node update checks
	TArray<int32> TargetPelvisChildIndices;
	InTargetSkeleton.GetChildrenIndicesRecursive(TargetPelvisIndex, TargetPelvisChildIndices);
	TargetPelvisSubtree.Init(false, InTargetSkeleton.BoneNames.Num());
	for (const int32 ChildIdx : TargetPelvisChildIndices)
	{
		TargetPelvisSubtree[ChildIdx] = true;
	}

	// TODO: Could auto-add pelvic bone, but then we have to have a separate interface for the settings?
	// Verify that the pelvic bone is in our list of tracking volumes
	const FName SourcePelvisBoneName = SourcePelvisBone;
	if (!Settings.TrackingVolumes.FindByPredicate([SourcePelvisBoneName](const FRelativeNodeSettingEntry& Entry){return Entry.SourceBone.BoneName == SourcePelvisBoneName;}))
	{
		InLog.LogWarning(FText::Format(LOCTEXT("MissingPelvicEntry", "{0}: No entry for pelvis bone in Tracking Volumes: {1}"), FText::FromName(GetName()), FText::FromName(SourcePelvisBone)));
		return false;
	}
	
	InitializeSkelInfo(InSourceSkeleton, InTargetSkeleton);
	
	// Add all pin bones to the source/target skel lookup tables
	InitializePinData(InProcessor);
	// Initialize runtime/floor graph
	InitializeRuntimeGraph(InProcessor);
	InitializeRuntimeVolumes(InProcessor);
	
#if WITH_EDITOR
	SetupDebugAttachComponents();
#endif
	
	// TODO: Possibly put this in general reset function
	// Force delta-data reset on reinit
	NodeDeltaData.Reset();
	bForceReset = true;
	bPelvisDampingInitialized = false;
	bResetAnimEdge = false;
	
	bIsInitialized = true;
	return bIsInitialized;
}

void FIKRetargetRelativePelvicMotionOp::Run(
	FIKRetargetProcessor& InProcessor,
	const double InDeltaTime,
	const TArray<FTransform>& InSourceGlobalPose,
	TArray<FTransform>& OutTargetGlobalPose)
{
#if WITH_EDITOR
	ResetDebugInfo();
#endif //WITH_EDITOR

	if (!bIsInitialized)
	{
		return;
	}
	
	// HACK to force reset whenever move to "emote-playing" override
	bForceReset = bForceReset || (!bResetAnimEdge && Settings.bResetAnimStart);
	bResetAnimEdge = Settings.bResetAnimStart;
	
	const bool bValidRoot = (SourceRootBoneIndex != INDEX_NONE);
	const FQuat SourceRootRot = (bValidRoot) ? InSourceGlobalPose[SourceRootBoneIndex].GetRotation() : FQuat::Identity;
	if (bForceReset)
	{
		PrevSourceRootRot = SourceRootRot;
	}
	const FQuat SourceRootDelta = SourceRootRot * PrevSourceRootRot.Inverse();
	PrevSourceRootRot = SourceRootRot;
	
	// Validated in Initialize
	const int32 SourcePelvisIdx = SourcePelvisIndex;
	const int32 TargetPelvisIdx = TargetPelvisIndex;

	// Initialize pose overlay per-frame
	TargetPoseOverlay.Reset(OutTargetGlobalPose);
	// Clear target container
	NodeTargetContainer.Reset(0);
	
	
	bUseBakedData = false;
	// // TODO: Remove old cache data
	// LoadAttribsFromNotifyCache();
	if (bValidBakeData)
	{
		// TODO: Generalize this or just do it on bake-side and filter?
		bUseBakedData = AssignPelvisOffsetAnchors();
	}
	
	// NOTE: baked pair data is already populated, but we compute runtime data later
	const FRelativeBodyGraphData& GraphData = (bUseBakedData) ? BakeGraphData : RuntimeGraphData;

	
	// Reset Frame bone constraints
	FrameBoneConstraints.Reset();
	
	// Initialize per-frame node data
	SetupNodeFrameData(GraphData, InProcessor, InSourceGlobalPose, TargetPoseOverlay);
	int32 PelvisNodeIdx = NodeFrameData.IndexOfByPredicate([TargetPelvisIdx](const FNodeTargetFrameData& Node){return Node.TargetSkelIndex == TargetPelvisIdx;});
	if (PelvisNodeIdx != INDEX_NONE)
	{
		NodeFrameData[PelvisNodeIdx].bAccumulateDelta = Settings.bSolveWithPelvisDamping;
		NodeFrameData[PelvisNodeIdx].bIsDamped = Settings.bSolveWithPelvisDamping;
	}
	else
	{
		return;
	}
	
	// Initialize (if reset) cross-frame node delta data
	SetupNodeDeltaData(GraphData, InSourceGlobalPose);
	
	
	// Drop floor node edges if floor is flipped relative to gravity
	VerifyFloorNode(GraphData);
	
	// Initialize targets (movable nodes)
	SetupRelativePelvicTarget(GraphData, InProcessor, TargetPelvisIdx);
	
	// Fail if we didn't properly set up pelvis target
	if (NodeTargetContainer.NumTargets() == 0)
	{
		return;
	}
	
	// We only need to store/update pelvis-subtree nodes until actual write at end
	TArray<int32, TInlineAllocator<32>> PelvisNodeBones;
	for (const FNodeTargetFrameData& Node : NodeFrameData)
	{
		// IsValidIndex also skips the floor node (GlobalIndicatorIndex) and unmapped nodes
		if (TargetPelvisSubtree.IsValidIndex(Node.TargetSkelIndex) && TargetPelvisSubtree[Node.TargetSkelIndex])
		{
			PelvisNodeBones.Add(Node.TargetSkelIndex);
		}
	}

	const double SourceScale = InProcessor.GetSourceScaleFactor();
	{
		// Initial guess Pelvis position based on Anchor Point
		FRelativeBodyTransform SourcePelvisBodyTfm;
		FRelativeBodyTransform TargetPelvisBodyTfm;
		const FNodeTargetFrameData PelvisNodeData = NodeFrameData[PelvisNodeIdx];
		ComputeBodyTransform(SourcePelvisBodyTfm, PelvisNodeData.SourceOffsetTfm, InSourceGlobalPose[SourcePelvisIdx], FQuat::Identity, SourceScale);
		ComputeBodyTransform(TargetPelvisBodyTfm, PelvisNodeData.TargetOffsetTfm, TargetPoseOverlay[TargetPelvisIdx], PelvisNodeData.TargetDeltaRot);

		const FVector SourceAnchorPos = ApplyBodyTransform(SourcePelvisBodyTfm, Settings.InitialAnchor);
		const FVector TargetAnchorPos = ApplyBodyTransform(TargetPelvisBodyTfm, Settings.InitialAnchor);
		const FVector AnchorDelta = Settings.InitialAnchorWeight * (SourceAnchorPos-TargetAnchorPos);
		TargetPoseOverlay.OverlayTransform(TargetPelvisIdx).AddToTranslation(AnchorDelta);
		// Apply delta to the node bones below the pelvis
		for (const int32 BoneIdx : PelvisNodeBones)
		{
			TargetPoseOverlay.OverlayTransform(BoneIdx).AddToTranslation(AnchorDelta);
		}
	}

	if (NodeFrameData[PelvisNodeIdx].bAccumulateDelta)
	{
		NodeDeltaData[PelvisNodeIdx].AccumDeltaPos = SourceRootDelta.RotateVector(NodeDeltaData[PelvisNodeIdx].AccumDeltaPos);
		const FVector AccumDelta = NodeDeltaData[PelvisNodeIdx].AccumDeltaPos;
		TargetPoseOverlay.OverlayTransform(TargetPelvisIdx).AddToTranslation(AccumDelta);
		// Apply delta to the node bones below the pelvis
		for (const int32 BoneIdx : PelvisNodeBones)
		{
			TargetPoseOverlay.OverlayTransform(BoneIdx).AddToTranslation(AccumDelta);
		}
	}

	// Setup pinned prop bones in target using pin bone settings
	PreupdateTargetPins(TargetPoseOverlay, InProcessor, InSourceGlobalPose);
    		
	// Copy/or just "init" active edge data only to use for pair constraints
	ActiveFrameData.LocalPairPts.SetNumUninitialized(2*NodeTargetContainer.NumActiveEdges());
	if (bUseBakedData)
	{
		// Just copy from baked data
		for (int32 ActiveEdgeIdx : NodeTargetContainer.GetActiveEdges())
		{
			const int32 EdgeIdx = NodeTargetContainer.GetEdgeIdx(ActiveEdgeIdx);
			ActiveFrameData.LocalPairPts[2*ActiveEdgeIdx+0] = BakeFrameData.LocalPairPts[2*EdgeIdx+0];
			ActiveFrameData.LocalPairPts[2*ActiveEdgeIdx+1] = BakeFrameData.LocalPairPts[2*EdgeIdx+1];
		}
	}
	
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

	// Update bone goals to relative IK positions
	TArray<FRelativeConstraintSolveResult> SolveDeltas;
#if WITH_EDITOR
	TArray<FDebugConstraintSpace> ConstraintSpaces;
#endif //WITH_EDITOR
	for (int32 iter=0; iter<Settings.MaxIterationNumber; iter++)
	{
		if (!bUseBakedData)
		{
			// TODO: Also need runtime setup, such as pin-bounds loaded in here (or update in target pin update above)
			// Compute runtime floor points for constraint solver
			ComputeRuntimePairData(ActiveFrameData, GraphData, InSourceGlobalPose, SourceScale);
		}
		
		FQuat FloorOrient;
		FVector FloorOffset;
		GetFloorData(FloorOrient, FloorOffset);
		
		// Setup compute constraint params
		FRelativeConstraintComputeParams ComputeParams = {
			Settings.bDebugDraw,
			Settings.bIgnoreSourceScale,
			Settings.DistanceWeightMode,
			Settings.DistanceThreshold,
			Settings.DistHalfPointLambda,
			0.0,
			0.5,
			Settings.FloorThreshold,
			Settings.FloorConstraintScalar,
			FloorOrient,
			FloorOffset,
			0.0,
			0.0
		};
		
		// Compute retarget local space pairs
		TArray<FNodeFloorResult> FloorResults;
		ComputePairConstraints(FrameBoneConstraints, FloorResults, SolverContext, ComputeParams, SourceScale);
		// Apply user node weights
		ApplyNodeWeights(GraphData);
		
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
			// Per-frame displacement relative to DistanceThreshold (x30 keeps the 30 fps magnitude), compared against the per-frame step
			// limits scaled by DampingStepScale
			Velocity[NodeIdx] = (!FMath::IsNearlyZero(Settings.DistanceThreshold)) ? 10*30*BoneDelta/Settings.DistanceThreshold : FVector::ZeroVector;
			// Velocity[NodeIdx] = BoneDelta;
		}
		
		// Pull solver params from op settings
		const double DampStepScale = TimeStepScale(InDeltaTime);
		FRelativeConstraintSolverParams SolverParams{
			Settings.ContributionSumWeight,
			Settings.MultiBoneRegularization,
			Settings.PropBoneRegularization,
			0.0,
			0.0,
			0.0,
			Settings.PelvisDampingLearningRate,
			Settings.PelvisDampingRange,
			DampStepScale,
		};
		
		// Apply prop damping if enabled and have already done initial solve (otherwise do normal solve)
		const bool bApplyDamping = Settings.bSolveWithPelvisDamping && bPelvisDampingInitialized;
		SolveConstraints(SolveDeltas, FrameBoneConstraints, SolverContext, Velocity, SolverParams, false, bApplyDamping);
		
#if WITH_EDITOR
		// Have to get pair spaces before overlay is updated
		BuildSolverPairSpaceDebugInfo(
			ConstraintSpaces,
			FrameBoneConstraints,
			NodeTargetContainer,
			GraphData,
			NodeFrameData,
			TargetPoseOverlay);
#endif //WITH_EDITOR
		
		// Update pose overlay from (solved) deltas
		const FVector PelvisBaseLoc = TargetPoseOverlay[TargetPelvisIdx].GetLocation();
		ApplyConstraintDeltas(SolverContext, SolveDeltas, {PelvisBaseLoc});
		const FVector PelvisUpdateLoc = TargetPoseOverlay[TargetPelvisIdx].GetLocation();
		const FVector ApplyDelta = PelvisUpdateLoc - PelvisBaseLoc;
		// Apply delta to the node bones below the pelvis
		for (const int32 BoneIdx : PelvisNodeBones)
		{
			TargetPoseOverlay.OverlayTransform(BoneIdx).AddToTranslation(ApplyDelta);
		}
		
		// Update delta accumulators for next frame
		UpdateConstraintNodeDeltas(SolverContext, SolveDeltas, {}, FloorResults, 1.0);
	}

#if WITH_EDITOR
	UpdateDebugInfo(GraphData, SourceScale, InProcessor, InSourceGlobalPose, TargetPoseOverlay, SolveDeltas, ConstraintSpaces);
#endif

	// Update pelvis bone and subtree
	if (!Settings.bDryRun || !Settings.bDebugDraw)
	{
		// Add pelvic bone delta to bone/children
		UpdatePelvisTarget(OutTargetGlobalPose, InProcessor, TargetPoseOverlay, TargetPelvisIdx);

		// Update Pin Bone
		for (int32 PinIdx=0; PinIdx < CheckPinData.Num(); ++PinIdx)
		{
			FRelativePinBoneData& PinData = CheckPinData[PinIdx];
			int32 TargetBoneIdx = PinData.TargetBoneIndex;
			const FVector SourcePinScale = FVector(SourcePinScales[PinIdx]);

			// A force-global prop bone always copies the source's global position for its pin,
			// regardless of the configured TranslationMode. Swap in/out on PinData directly to
			// avoid copying the whole (FTransform-heavy) struct just to override one enum.
			const int32 NodeIdx = (PinNodeFrameIndex.IsValidIndex(PinIdx)) ? PinNodeFrameIndex[PinIdx] : INDEX_NONE;
			const EPinBoneTranslationMode SavedTranslationMode = PinData.TranslationMode;
			if (GraphData.Nodes.IsValidIndex(NodeIdx) && GraphData.Nodes[NodeIdx].bForceGlobal)
			{
				PinData.TranslationMode = EPinBoneTranslationMode::CopyGlobalPosition;
			}
			FTransform PinTransform = ComputePinBoneTransform(PinData, SourcePinScale, InProcessor, InSourceGlobalPose, OutTargetGlobalPose);
			PinData.TranslationMode = SavedTranslationMode;

			OutTargetGlobalPose[TargetBoneIdx] = PinTransform;
		}

		// Mark damping initialized after first solve/apply
		bPelvisDampingInitialized = true;
	}
}

void FIKRetargetRelativePelvicMotionOp::AnimGraphPreUpdateMainThread(USkeletalMeshComponent& SourceMeshComponent, USkeletalMeshComponent& TargetMeshComponent)
{
	bValidBakeData = false;
	if (!IsEnabled() || !bIsInitialized)
	{
		return;
	}
	
	const FTransform CompTfm = SourceMeshComponent.GetComponentTransform();
	UpdateFloorData(CompTfm);
	
	bValidBakeData = FRelativeBodyAttribDataLoader::LoadAttribData(BakeGraphData, BakeFrameData, 0, SourceMeshComponent, AnnotationCache);
	
#if WITH_EDITOR
	// Feed editor-only debug-attach preview components into their matching pin
	HookupDebugAttachComponents(TargetMeshComponent);
#endif
	
	// TODO: Gate on baked data (or other things)?
	UpdateCheckPinData(SourceMeshComponent, TargetMeshComponent);
	
	// CacheNotifyData.AnimGraphPreUpdate(SourceMeshComponent, TargetMeshComponent);
}

void FIKRetargetRelativePelvicMotionOp::OnPlaybackReset()
{
	bForceReset = true;
}

FIKRetargetOpSettingsBase* FIKRetargetRelativePelvicMotionOp::GetSettings()
{
	return &Settings;
}

const UScriptStruct* FIKRetargetRelativePelvicMotionOp::GetSettingsType() const
{
	return FIKRetargetRelativePelvicMotionOpSettings::StaticStruct();
}

const UScriptStruct* FIKRetargetRelativePelvicMotionOp::GetType() const
{
	return FIKRetargetRelativePelvicMotionOp::StaticStruct();
}

FIKRetargetRelativePelvicMotionOpSettings UIKRetargetRelativePelvicMotionController::GetSettings()
{
	if (!HasOpSettings(TEXT("GetSettings")))
	{
		return {};
	}
	return *reinterpret_cast<FIKRetargetRelativePelvicMotionOpSettings*>(OpSettingsToControl);
}

void UIKRetargetRelativePelvicMotionController::SetSettings(FIKRetargetRelativePelvicMotionOpSettings InSettings)
{
	if (!HasOpSettings(TEXT("SetSettings")))
	{
		return;
	}
	ApplySettings(TEXT("SetSettings"), FIKRetargetRelativePelvicMotionOpSettings::StaticStruct(), InSettings);
}

// FIKRetargetRelativePelvicMotionOp private functions

void FIKRetargetRelativePelvicMotionOp::InitializeSkelInfo(const FRetargetSkeleton& InSourceSkeleton, const FTargetSkeleton& InTargetSkeleton)
{
	SourceInitPose = InSourceSkeleton.RetargetPoses.FindRetargetPoseByName(InSourceSkeleton.RetargetPoses.CurrentRetargetPoseName);
	TargetInitPose = InTargetSkeleton.RetargetPoses.FindRetargetPoseByName(InTargetSkeleton.RetargetPoses.CurrentRetargetPoseName);
	
	if (!SourceInitPose || !TargetInitPose)
	{
		SourceInitPose = nullptr;
		TargetInitPose = nullptr;
	}
}

void FIKRetargetRelativePelvicMotionOp::InitializePinData(const FIKRetargetProcessor& Processor)
{
	// get skeletons we are copying from/to
	const FRetargetSkeleton& SourceSkeleton = Processor.GetSkeleton(ERetargetSourceOrTarget::Source);
	const FRetargetSkeleton& TargetSkeleton = Processor.GetSkeleton(ERetargetSourceOrTarget::Target);

	// get retarget pose of source and target
	const TArray<FTransform>& SourceRetargetRefPose = SourceSkeleton.RetargetPoses.GetGlobalRetargetPose();
	const TArray<FTransform>& TargetRetargeRefPose = TargetSkeleton.RetargetPoses.GetGlobalRetargetPose();

	SettingsPinIndex.Init(INDEX_NONE, Settings.CheckPropBones.Num());
	CheckPinData.Reset(Settings.CheckPropBones.Num());
	SourcePinScales.Reset(Settings.CheckPropBones.Num());
	// for (const FPinBoneSettings& PinBoneInfo : Settings.CheckPropBones)
	for (int32 SettingId = 0; SettingId < Settings.CheckPropBones.Num(); ++SettingId)
	{
		const FPinBoneSettings& PinBoneInfo = Settings.CheckPropBones[SettingId];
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

		SettingsPinIndex[SettingId] = CheckPinData.Num();
		CheckPinData.Add(PinData);
		SourcePinScales.Add(1.0);
	}
}

void FIKRetargetRelativePelvicMotionOp::InitializeRuntimeGraph(const FIKRetargetProcessor& Processor)
{
	// This is basically irrelevant for runtime
	// TODO: We do need delta reset functionality based on some runtime thresholds or something
	RuntimeGraphData.UID = 0;
	
	const int32 GuessNumPins = CheckPinData.Num();
	const int32 NumTracking = Settings.TrackingVolumes.Num();
	
	// Clear nodes, edges, etc.
	const int32 GuessNodeNum = NumTracking + (GuessNumPins + 1);
	const int32 GuessEdgeNum = NumTracking * (GuessNumPins + 1);
	
	// Convenience accessors for nodes/edges/edgenodes subarrays
	TArray<FRelativeBodyNodeData>& RelNodes = RuntimeGraphData.Nodes;
	TArray<FRelativeBodyPairData>& RelEdges = RuntimeGraphData.Edges;
	TArray<FRelativeBodyEdgeNodeData>& RelEdgeNodes = RuntimeGraphData.EdgeNodes;
	
	RelNodes.Reset(GuessNodeNum);
	RelEdges.Reset(GuessEdgeNum);
	RelEdgeNodes.Reset(2*GuessEdgeNum);
	
	// Add all tracking (non-moving relative to animation volumes)
	for (const FRelativeNodeSettingEntry& TrackingVolume : Settings.TrackingVolumes)
	{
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
	}
	
	// Add special "Floor" node
	static const FName FloorName("Floor");
	const int32 FloorNodeIdx = RelNodes.Num();
	const int32 FloorOffsetIdx = 0;
	RelNodes.Add({
		FloorName,
		FTransform::Identity,
		true,
		false,
		false,
		false
	});
	
	for (int32 TrackingIdx = 0; TrackingIdx < NumTracking; ++TrackingIdx)
	{
		int32 NodeIdxA = TrackingIdx + FloorOffsetIdx;
		RelEdgeNodes.Add({static_cast<int8>(NodeIdxA), true});
		RelEdgeNodes.Add({static_cast<int8>(FloorNodeIdx), false});
		RelEdges.Add({ERelativeBodyNodeConstraintType::Normal, FVector3f::UpVector});
	}

	// Add all pin nodes
	for (int32 PinIdx=0; PinIdx < Settings.CheckPropBones.Num(); ++PinIdx)
	{
		// Skip unmapped pins
		const FPinBoneSettings& PinBone = Settings.CheckPropBones[PinIdx];
		if (SettingsPinIndex[PinIdx] == INDEX_NONE)
		{
			continue;
		}
    	
		const FName SourceBoneName = PinBone.SourceBone.BoneName;
		const int32 PinNodeIdx = RelNodes.Num();
		RelNodes.Add({
			SourceBoneName,
			FTransform::Identity,
			true,
			true,
			false,
			false
		});

		for (int32 TrackingIdx = 0; TrackingIdx < NumTracking; ++TrackingIdx)
		{
			RelEdgeNodes.Add({static_cast<int8>(TrackingIdx), true});
			RelEdgeNodes.Add({static_cast<int8>(PinNodeIdx), false});
			RelEdges.Add({ERelativeBodyNodeConstraintType::Full, FVector3f::ZeroVector});
		}
	}
}

void FIKRetargetRelativePelvicMotionOp::InitializeRuntimeVolumes(const FIKRetargetProcessor& Processor)
{
	const int32 NumNodes = RuntimeGraphData.Nodes.Num();
	const int32 NumVolumes = Settings.TrackingVolumes.Num();
	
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
}


void FIKRetargetRelativePelvicMotionOp::PreupdateTargetPins(
	FPoseOverlay& OutPoseOverlay,
	const FIKRetargetProcessor& Processor,
	const TArray<FTransform>& SourcePose)
{
	const FRelativeBodyGraphData& GraphData = (bUseBakedData) ? BakeGraphData : RuntimeGraphData;

	for (int32 PinIdx=0; PinIdx < CheckPinData.Num(); ++PinIdx)
	{
		FRelativePinBoneData& PinData = CheckPinData[PinIdx];
		int32 TargetBoneIdx = PinData.TargetBoneIndex;
		const FVector SourcePinScale = FVector(SourcePinScales[PinIdx]);

		// A force-global prop bone always copies the source's global position for its pin,
		// regardless of the configured TranslationMode. Swap in/out on PinData directly to avoid
		// copying the whole (FTransform-heavy) struct just to override one enum.
		const int32 NodeIdx = (PinNodeFrameIndex.IsValidIndex(PinIdx)) ? PinNodeFrameIndex[PinIdx] : INDEX_NONE;
		const EPinBoneTranslationMode SavedTranslationMode = PinData.TranslationMode;
		if (GraphData.Nodes.IsValidIndex(NodeIdx) && GraphData.Nodes[NodeIdx].bForceGlobal)
		{
			PinData.TranslationMode = EPinBoneTranslationMode::CopyGlobalPosition;
		}
		FTransform PinTransform = ComputePinBoneTransform(PinData, SourcePinScale, Processor, SourcePose, OutPoseOverlay.GetBasePose());
		PinData.TranslationMode = SavedTranslationMode;

		OutPoseOverlay.OverlayTransform(TargetBoneIdx) = PinTransform;
	}
}

void FIKRetargetRelativePelvicMotionOp::UpdatePelvisTarget(TArray<FTransform>& OutTargetPose, const FIKRetargetProcessor& Processor, const FPoseOverlay& PoseOverlay, int32 TargetPelvisIdx)
{
	// TODO: Could just return applied delta directly, but this just takes the data from update applydelta makes
	const FVector PelvisBaseLoc = PoseOverlay.GetBasePose()[TargetPelvisIdx].GetLocation();
	const FVector PelvisUpdateLoc = PoseOverlay[TargetPelvisIdx].GetLocation();
	
	const FVector ApplyDelta = Settings.OpBlendAlpha*UE::RelativeIK::GetEditorBlendScale()*(PelvisUpdateLoc - PelvisBaseLoc);
	
	// Apply to pelvis
	OutTargetPose[TargetPelvisIdx].AddToTranslation(ApplyDelta);
	
	// Apply delta to all bones below the pelvis
	for (TConstSetBitIterator<> It(TargetPelvisSubtree); It; ++It)
	{
		OutTargetPose[It.GetIndex()].AddToTranslation(ApplyDelta);
	}
}

void FIKRetargetRelativePelvicMotionOp::UpdateCheckPinData(const USkeletalMeshComponent& SourceMeshComponent, const USkeletalMeshComponent& TargetMeshComponent)
{
	// Currently assuming at most 9 simultaneous volumes needed (across all pins)
	PinNodeVolumes.Reset(CheckPinData.Num(), 9);
	for (int32 SettingsIdx = 0; SettingsIdx < SettingsPinIndex.Num(); ++SettingsIdx)
	{
		const int32 PinIdx = SettingsPinIndex[SettingsIdx];
		if (PinIdx == INDEX_NONE || !Settings.CheckPropBones.IsValidIndex(SettingsIdx))
		{
			continue;
		}
		
		// This requires we hit every pinIdx in order
		PinNodeVolumes.AddNode();
		CheckPinData[PinIdx].bIntersectPin = Settings.CheckPropBones[SettingsIdx].bIntersectPin;
		CheckPinData[PinIdx].bIsForceFixed = Settings.CheckPropBones[SettingsIdx].bPropIsForceFixed;
		CheckPinData[PinIdx].RuntimeOffsetAdjust = Settings.CheckPropBones[SettingsIdx].RuntimeOffsetAdjust;
		CheckPinData[PinIdx].TranslationMode = Settings.CheckPropBones[SettingsIdx].TranslationMode;
		CheckPinData[PinIdx].RotationMode = Settings.CheckPropBones[SettingsIdx].RotationMode;
		CheckPinData[PinIdx].ScaleMode = Settings.CheckPropBones[SettingsIdx].ScaleMode;
		CheckPinData[PinIdx].AttachScale = Settings.CheckPropBones[SettingsIdx].AttachScale;
		
		// TODO: Also a hack to assume scales are same, but probably fine for our cases
		const FTransform SourceTfm = SourceMeshComponent.GetBoneTransform(CheckPinData[PinIdx].SourceBoneIndex, FTransform::Identity);
		SourcePinScales[PinIdx] = SourceTfm.GetScale3D()[0];
		
		USceneComponent* Component = Settings.CheckPropBones[SettingsIdx].AttachedComponent;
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
		
		const bool bUseStaticBounds = Settings.CheckPropBones[SettingsIdx].bUseStaticBounds;
		const bool bUsePhysVolumes = Settings.CheckPropBones[SettingsIdx].bUsePhysicsAssetClosestPoint;
		
		const FTransform& ParentTfm = TargetMeshComponent.GetBoneTransform(CheckPinData[PinIdx].TargetBoneIndex);
		const FTransform RelativeTfm = CompTfm.GetRelativeTransform(ParentTfm);
		
		// TODO: Clean up this code
		if (const USkeletalMeshComponent* SkelMesh = Cast<USkeletalMeshComponent>(Component))
		{
			const USkeletalMesh* SkelMeshAsset = SkelMesh->GetSkeletalMeshAsset();
			const UPhysicsAsset* BasePhysAsset = (SkelMeshAsset) ? SkelMeshAsset->GetPartial<FSkeletalMeshEngineData>().GetPhysicsAsset() : nullptr;
			const UPhysicsAsset* PhysAsset = (SkelMesh->PhysicsAssetOverride) ? SkelMesh->PhysicsAssetOverride.Get() : BasePhysAsset;
			bool bFoundShape = false;
			if (bUsePhysVolumes && PhysAsset)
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
						PinNodeVolumes.AddNodeElem(ShapeVol);
					}
				}
			}
			
			if (!bUsePhysVolumes || !bFoundShape)
			{
				const FBoxSphereBounds Bounds = (bUseStaticBounds && SkelMeshAsset) ? SkelMeshAsset->GetBounds() : Component->GetLocalBounds();
			
				const FRelativeBodyVolumeShape BoundVol{
					ERelativeBodyVolumeShapeType::Box,
					RelativeTfm.TransformPosition(Bounds.Origin),
					RelativeTfm.GetRotation(),
					Bounds.BoxExtent * RelativeTfm.GetScale3D()
				};
				
				PinNodeVolumes.AddNodeElem(BoundVol);
			}
		}
		else if (const UStaticMeshComponent* StaticMesh = Cast<UStaticMeshComponent>(Component))
		{
			bool bFoundShape = false;
			const UBodySetup* BodySetup = StaticMesh->GetPhysicsBodySetup();
			if (bUsePhysVolumes && BodySetup)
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
					PinNodeVolumes.AddNodeElem(ShapeVol);
				}
			}
			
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
			
				PinNodeVolumes.AddNodeElem(BoundVol);
			}
		}
		else
		{
			const FBoxSphereBounds Bounds = Component->GetLocalBounds();
			FRelativeBodyVolumeShape BoundVol{
				ERelativeBodyVolumeShapeType::Box,
				RelativeTfm.TransformPosition(Bounds.Origin),
				RelativeTfm.GetRotation(),
				Bounds.BoxExtent * RelativeTfm.GetScale3D()
			};
			
			PinNodeVolumes.AddNodeElem(BoundVol);
		}
	}
}

void FIKRetargetRelativePelvicMotionOp::SetupNodeFrameData(
	const FRelativeBodyGraphData& GraphData, 
	const FIKRetargetProcessor& Processor,
	const TArray<FTransform>& SourcePose,
	const FPoseOverlay& PoseOverlay)
{
	const FRetargetSkeleton& SourceSkel = Processor.GetSkeleton(ERetargetSourceOrTarget::Source);
	const FRetargetSkeleton& TargetSkel = Processor.GetSkeleton(ERetargetSourceOrTarget::Target);
	
	// Use last-index + 1 for "Global" bone (currently used for Floor constraints)
	GlobalIndicatorIndex = FMath::Max(SourceSkel.BoneNames.Num(), TargetSkel.BoneNames.Num());
	
	const int32 NumNodes = GraphData.Nodes.Num();
	GraphFloorNodeIndex = INDEX_NONE;
	NodeFrameData.Init({}, NumNodes);
	
	NodePinIndex.Init(INDEX_NONE, NumNodes);
	PinNodeFrameIndex.Init(INDEX_NONE, CheckPinData.Num());

	const TArray<FRelativeBodyNodeData>& RuntimeNodeData = RuntimeGraphData.Nodes;
	
	// Setup node runtime data
	static const FName FloorName("Floor");
	for (int32 NodeIdx=0; NodeIdx < GraphData.Nodes.Num(); ++NodeIdx)
	{
		// TODO: More general special (global) bone handling
		FName TargetBoneName = NAME_None;
		bool bGlobalBone = GraphData.Nodes[NodeIdx].BoneName == FloorName;
		if (!bGlobalBone)
		{
			// TODO: If we move to hybrid graph, fix this up to direct-index match
			const FName NodeBone = GraphData.Nodes[NodeIdx].BoneName;
			const int32 RuntimeNodeIdx = (bUseBakedData) ? RuntimeNodeData.IndexOfByPredicate([NodeBone](const FRelativeBodyNodeData& Node){return Node.BoneName == NodeBone;}) : NodeIdx;
			
			// Standard bone/mapping handling (get indices in source/target skel)
			FName SourceBoneName = GraphData.Nodes[NodeIdx].BoneName;
			int32 SourceBoneIdx = SourceSkel.FindBoneIndexByName(SourceBoneName);
			if (SourceBoneIdx == INDEX_NONE)
			{
				continue;
			}
			
			TargetBoneName = ApplyBodyMap(SourceBoneName);
			int32 TargetBoneIdx = TargetSkel.FindBoneIndexByName(TargetBoneName);
			if (TargetBoneIdx == INDEX_NONE)
			{
				continue;
			}
			
			NodeFrameData[NodeIdx].SourceSkelIndex = SourceBoneIdx;
			NodeFrameData[NodeIdx].TargetSkelIndex = TargetBoneIdx;
			
			// Make per-frame node->pin mapping (INDEX_NONE if not pin)
			const int32 PinIdx = CheckPinData.IndexOfByPredicate([SourceBoneIdx](const FRelativePinBoneData& Pin){return (Pin.SourceBoneIndex == SourceBoneIdx);});
			if (PinIdx != INDEX_NONE)
			{
				NodePinIndex[NodeIdx] = PinIdx;
				PinNodeFrameIndex[PinIdx] = NodeIdx;
			}

			// TODO: This is a lot of code, potentially make some helpers for some of these
			// Set up bone delta if valid poses
			if (SourceInitPose != nullptr)
			{
				const FQuat SourceRot = SourceInitPose->GlobalPose[SourceBoneIdx].GetRotation();
				const FQuat TargetInvRot = TargetInitPose->GlobalPose[TargetBoneIdx].GetRotation().Inverse();
				
				// Drop ref-delta on global-rotation attach bones as we don't keep ref relative pose
				const bool bPinGlobalRot = (PinIdx != INDEX_NONE) && (CheckPinData[PinIdx].RotationMode == EPinBoneRotationMode::CopyGlobalRotation); 
				const bool bValidRot = (!SourceRot.ContainsNaN() && !TargetInvRot.ContainsNaN() && !bPinGlobalRot);
				NodeFrameData[NodeIdx].TargetDeltaRot = (bValidRot) ? TargetInvRot * SourceRot : FQuat::Identity;
			}
			
			// TODO: This is now "unified" somewhat between baked/runtime, however it'd be nice to unify better (compute volumes for all setups?)
			NodeFrameData[NodeIdx].SourceOffsetTfm = GraphData.Nodes[NodeIdx].LocalOffsetTfm;
			
			// TODO: This is a bit of a hack for the runtime-case
			const FKShapeElem* ShapeElem = FRelativeBodyPhysHelpers::FindBodyShape(TargetPhysicsAsset, TargetBoneName);
			NodeFrameData[NodeIdx].TargetOffsetTfm = (ShapeElem) ? FRelativeBodyPhysHelpers::GetPackedTransform(ShapeElem) : FTransform::Identity;
			
			// Try to match runtime node entry to weight settings entry
			const FRelativeNodeSettingEntry* EntryPtr = GetRuntimeSettingEntry(RuntimeNodeIdx);
			
			// TODO: Settings lookup is broken for pins, need to fix this properly
			// Always passthrough weight on bake (if node found)
			if (bUseBakedData)
			{
				// Set weight if we are using baked or have valid volume
				NodeFrameData[NodeIdx].Weight = (EntryPtr != nullptr) ? EntryPtr->Weight : 1.0;
			}
			else
			{
				// Passthrough weight on valid volume
				const bool bValidVolume = (PinIdx != INDEX_NONE) ? (PinNodeVolumes.NodeVolumeCount(PinIdx) > 0) : (!GetSourceRuntimeVolumes(NodeIdx).IsEmpty());
				// TODO: Probably set default to 0 once pins retrun valid entries (or consider 1.0 all the time)
				const double Weight = (EntryPtr != nullptr) ? EntryPtr->Weight : 1.0;
				// Set weight if we are using baked or have valid volume
				NodeFrameData[NodeIdx].Weight = (bValidVolume) ? Weight : 0.0;
			}
			
			// Downweight for source-scales that are very small
			if (PinIdx != INDEX_NONE)
			{
				// TODO: Cleanup the pin/node interface if we can
				// Need to set this up earlier so we actually can gate properly
				const FRelativePinBoneData& PinBone = CheckPinData[PinIdx];
				// Pull source/attach scale factor
				const double SourcePinScale = (PinBone.ScaleMode == EPinBoneScaleMode::CopySourceScale) ? SourcePinScales[PinIdx] : PinBone.AttachScale;
				
				// Use base-scale w/ small (0.01-0.1 -> 0-1 lerp) to mask low-scale "invis" props/weapons
				const double MinScaleThresh = 0.01 + UE_KINDA_SMALL_NUMBER;
				const double MaxScaleThresh = 0.1;
				const double LinearMapScale = (SourcePinScale - MinScaleThresh) / (MaxScaleThresh - MinScaleThresh);
				const double WeightModifier = FMath::Clamp(LinearMapScale, 0.0, 1.0);
				NodeFrameData[NodeIdx].Weight *= WeightModifier;
			}
			
			// Use source transforms for props (not retargeted for now)
			const bool bAttachBone = GraphData.Nodes[NodeIdx].bAttachBone;
			if (bAttachBone)
			{
				NodeFrameData[NodeIdx].TargetOffsetTfm = GraphData.Nodes[NodeIdx].LocalOffsetTfm;
			}
		}
		else
		{
			// Special "global" bone, always > Source/Target skel bones length
			GraphFloorNodeIndex = NodeIdx;
			NodeFrameData[NodeIdx].SourceSkelIndex = GlobalIndicatorIndex;
			NodeFrameData[NodeIdx].TargetSkelIndex = GlobalIndicatorIndex;
			
			// TODO: Do we allow floor node weight to affect baked data?
			NodeFrameData[NodeIdx].Weight = (!bUseBakedData) ? Settings.GroundConstraintWeight : 1.0;
		}
		
		NodeFrameData[NodeIdx].bAccumulateDelta = false;
		NodeFrameData[NodeIdx].bIsDamped = false;
	}
	
	// Setup plane edges special handling for floor (runtime vs. bake cases)
	EdgeFrameData.Init({}, GraphData.Edges.Num());
	for (int32 EdgeIdx=0; EdgeIdx < GraphData.Edges.Num(); ++EdgeIdx)
	{
		EdgeFrameData[EdgeIdx].bIsBaked = bUseBakedData;
		EdgeFrameData[EdgeIdx].ConstraintType = GraphData.Edges[EdgeIdx].ConstraintType;
	}
}

void FIKRetargetRelativePelvicMotionOp::SetupNodeDeltaData(const FRelativeBodyGraphData& GraphData, const TArray<FTransform>& SourcePose)
{
	// Initialize/reset delta data if sizes/hash don't match (otherwise we leave it alone to keep delta data stable)
	bool bChangedGraphData = GraphUID != GraphData.UID;
	bool bIncompatSize = NodeFrameData.Num() != NodeDeltaData.Num();
	if (bForceReset || bIncompatSize || bChangedGraphData)
	{
		GraphUID = GraphData.UID;
		NodeDeltaData.SetNumUninitialized(NodeFrameData.Num());
		for (int32 NodeIdx=0; NodeIdx < NodeFrameData.Num(); ++NodeIdx)
		{
			int32 SourceIdx = NodeFrameData[NodeIdx].SourceSkelIndex;
			const FTransform SourceTfm = (SourcePose.IsValidIndex(SourceIdx)) ? SourcePose[SourceIdx] : FTransform::Identity;
			NodeDeltaData[NodeIdx].PrevSourceLocation = SourceTfm.GetLocation();
			NodeDeltaData[NodeIdx].PrevSourceRotation = SourceTfm.GetRotation();
			// TODO: Not used in pelvic motion so can just zero for now
			NodeDeltaData[NodeIdx].AnchorLocation = FVector::ZeroVector;
			// NOTE: unused but should still probably initialize
			NodeDeltaData[NodeIdx].AccumDeltaPos = FVector::ZeroVector;
			NodeDeltaData[NodeIdx].AccumPushOutPos = FVector::ZeroVector;
			NodeDeltaData[NodeIdx].AccumDeltaScale = 0.0;
		}
		
		bForceReset = false;
		bPelvisDampingInitialized = false;
	}
}

void FIKRetargetRelativePelvicMotionOp::SetupRelativePelvicTarget(const FRelativeBodyGraphData& GraphData, const FIKRetargetProcessor& Processor, int32 TargetPelvisIdx)
{
	// Find pelvic bone node
	int32 PelvisNodeIdx = NodeFrameData.IndexOfByPredicate([TargetPelvisIdx](const FNodeTargetFrameData& Node){return Node.TargetSkelIndex == TargetPelvisIdx;});
	if (PelvisNodeIdx == INDEX_NONE)
	{
		return;
	}
	
	// Add pelvis bone target
	NodeTargetContainer.AddTarget(PelvisNodeIdx, TargetPelvisBone, INDEX_NONE);
	
	// Link targets to actual edges
	const int32 NumEdgeNodes = GraphData.EdgeNodes.Num();
	TArray<FTargetEffectPair> EffectPairs;
	EffectPairs.Reset(NumEdgeNodes);
	for (int32 EdgeNodeIdx=0; EdgeNodeIdx < NumEdgeNodes; ++EdgeNodeIdx)
	{
		const int32 OtherEdgeNodeIdx = EdgeNodeIdx ^ 0x01;
		
		const int32 NodeIdx = GraphData.EdgeNodes[EdgeNodeIdx].NodeIndex;
		const int32 OtherNodeIdx = GraphData.EdgeNodes[OtherEdgeNodeIdx].NodeIndex;
		
		// Don't add zero-weight nodes to target effects
		if (FMath::IsNearlyZero(NodeFrameData[NodeIdx].Weight) || FMath::IsNearlyZero(NodeFrameData[OtherNodeIdx].Weight))
		{
			continue;
		}
		
		// Check if this is a pelvis offset anchor (body-side of edge that should "pull" pelvis)
		const FRelativeBodyEdgeNodeData& EdgeNode = GraphData.EdgeNodes[EdgeNodeIdx];
		if (!EdgeNode.bPelvisOffsetAnchor)
		{
			continue;
		}
		
		// Effect node for pelvis target is it's OWN index (not other index in pair)
		EffectPairs.Add({0,EdgeNodeIdx});
	}
	
	NodeTargetContainer.AddTargetEffects(NumEdgeNodes, EffectPairs);
}

void FIKRetargetRelativePelvicMotionOp::ComputeRuntimePairData(FRelativeBodyFrameData& PairData, const FRelativeBodyGraphData& GraphData, const TArray<FTransform>& SourcePose, double SourceScale)
{
	PairData.LocalPairPts.Init(FVector3f::ZeroVector, 2*NodeTargetContainer.NumActiveEdges());
	
	// Skip computations if we don't have a floor node in graph
	if (GraphFloorNodeIndex == INDEX_NONE)
	{
		return;
	}
	
	// TODO: We can check this later (per-edge) if we want to support non-floor runtime edges
	/*if (FMath::IsNearlyZero(NodeFrameData[GraphFloorNodeIndex].Weight))
	{
		return;
	}*/
	
	FQuat FloorOrient;
	FVector FloorOffset;
	GetFloorData(FloorOrient, FloorOffset);
	// TODO: May also need to handle scale-pivot cases
	const FTransform FloorTfm = BuildFloorTransform(FloorOrient, FloorOffset, SourceScale);
	
	const double ScaledFloorThresh = (Settings.bIgnoreSourceScale) ? Settings.FloorThreshold * SourceScale : Settings.FloorThreshold;
	const double ScaledSmoothMinK = (Settings.bIgnoreSourceScale) ? Settings.SmoothMinK * SourceScale : Settings.SmoothMinK;
	
	for (int32 ActiveEdgeIdx : NodeTargetContainer.GetActiveEdges())
	{
		const int32 EdgeIdx = NodeTargetContainer.GetEdgeIdx(ActiveEdgeIdx);

		const int32 NodeIdxA = GraphData.EdgeNodes[2*EdgeIdx+0].NodeIndex;
		const int32 NodeIdxB = GraphData.EdgeNodes[2*EdgeIdx+1].NodeIndex;
		
		// TODO: Potentially could support non-floor runtime edges
		if (NodeIdxB != GraphFloorNodeIndex)
		{
			NodeTargetContainer.DisableEdge(ActiveEdgeIdx);
			continue;
		}

		// Early-out on user weight (node/edge) — already resolved earlier this frame in SetupNodeFrameData.
		const double NodeWeightA = NodeFrameData[NodeIdxA].Weight;
		const double NodeWeightB = NodeFrameData[NodeIdxB].Weight;
		if (FMath::IsNearlyZero(NodeWeightA) || FMath::IsNearlyZero(NodeWeightB))
		{
			NodeTargetContainer.DisableEdge(ActiveEdgeIdx);
			continue;
		}

		const int32 SourceBoneIdxA = NodeFrameData[NodeIdxA].SourceSkelIndex;
		if (SourceBoneIdxA == INDEX_NONE)
		{
			continue;
		}

		const FTransform& SourceBoneTfmA = SourcePose[SourceBoneIdxA];
		TConstArrayView<FRelativeBodyVolumeShape> VolumesA = GetSourceRuntimeVolumes(NodeIdxA);
		
		double DistOffset;
		FVector SurfaceA;
		FVector PlanePt;
		const double FloorDist = FRelativeBodyVolumeHelpers::ComputeClosestFloorWeightedVolumes(DistOffset, SurfaceA, PlanePt, SourceBoneTfmA, FloorTfm, VolumesA, ScaledSmoothMinK, SourceScale);
		if (FloorDist < -ScaledFloorThresh)
		{
			NodeTargetContainer.DisableEdge(ActiveEdgeIdx);
			continue;
		}
			
		// TODO: Do we need to add in runtime smoothing for the floor-case too?
			
		// Convert world-space surface points into body-local space — same ComputeBodyTransform/InverseBodyTransform
		// round-trip, same SourceScale, that ComputePairConstraints will use to expand these points back to world.
		FRelativeBodyTransform BodyTfmA;
		FRelativeBodyTransform BodyTfmB;
		ComputeBodyTransform(BodyTfmA, NodeFrameData[NodeIdxA].SourceOffsetTfm, SourceBoneTfmA, FQuat::Identity, SourceScale);
		ComputeBodyTransform(BodyTfmB, NodeFrameData[NodeIdxB].SourceOffsetTfm, FloorTfm, FQuat::Identity, SourceScale);

		PairData.LocalPairPts[2*ActiveEdgeIdx+0] = FVector3f(InverseBodyTransform(BodyTfmA, SurfaceA));
		PairData.LocalPairPts[2*ActiveEdgeIdx+1] = FVector3f(InverseBodyTransform(BodyTfmB, PlanePt));
	}
}

TConstArrayView<FRelativeBodyVolumeShape> FIKRetargetRelativePelvicMotionOp::GetSourceRuntimeVolumes(int32 NodeIdx) const
{
	if (NodePinIndex.IsValidIndex(NodeIdx) && NodePinIndex[NodeIdx] != INDEX_NONE)
	{
		return PinNodeVolumes.GetNodeVolumes(NodePinIndex[NodeIdx]);
	}
	
	return BaseSourceNodeVolumes.GetNodeVolumes(NodeIdx);
}

void FIKRetargetRelativePelvicMotionOp::ApplyNodeWeights(const FRelativeBodyGraphData& GraphData)
{
	for (int32 ActiveEdgeIdx : NodeTargetContainer.GetActiveEdges())
	{
		const int32 EdgeIdx = NodeTargetContainer.GetEdgeIdx(ActiveEdgeIdx);
		
		const int32 NodeIdxA = GraphData.EdgeNodes[2*EdgeIdx+0].NodeIndex;
		const int32 NodeIdxB = GraphData.EdgeNodes[2*EdgeIdx+1].NodeIndex;
		
		const double NodeWeightA = NodeFrameData[NodeIdxA].Weight;
		const double NodeWeightB = NodeFrameData[NodeIdxB].Weight;
		
		const double WeightMultiplier = sqrt(NodeWeightA * NodeWeightB);
		FrameBoneConstraints[2*ActiveEdgeIdx+0].Weight *= WeightMultiplier;
		FrameBoneConstraints[2*ActiveEdgeIdx+1].Weight *= WeightMultiplier;
	}
}


const FRelativeNodeSettingEntry* FIKRetargetRelativePelvicMotionOp::GetRuntimeSettingEntry(int32 NodeIdx) const
{
	// Return just the index in tracking volumes (can be past end if it's the floor node but that shouldn't happen anyway)
	if (!Settings.TrackingVolumes.IsValidIndex(NodeIdx))
	{
		return nullptr;
	}
	
	return &Settings.TrackingVolumes[NodeIdx];
}

void FIKRetargetRelativePelvicMotionOp::VerifyFloorNode(const FRelativeBodyGraphData& GraphData)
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

void FIKRetargetRelativePelvicMotionOp::GetFloorData(FQuat& OutFloorOrient, FVector& OutFloorOffset) const
{
	OutFloorOrient = FloorOrientComp;
	OutFloorOffset = FloorOffsetComp;
}

void FIKRetargetRelativePelvicMotionOp::UpdateFloorData(const FTransform& WorldTfm)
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


FName FIKRetargetRelativePelvicMotionOp::ApplyBodyMap(FName BodyName) const
{
	if (Settings.BodyMapping.IsEmpty() || !Settings.BodyMapping.Contains(BodyName))
	{
		return BodyName;
	}

	return Settings.BodyMapping[BodyName];
}

int32 FIKRetargetRelativePelvicMotionOp::FindRootBoneIndex(const FRetargetSkeleton& Skeleton, const int32 PelvisBoneIdx)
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

bool FIKRetargetRelativePelvicMotionOp::AssignPelvisOffsetAnchors()
{
	bool bAnyAnchors = false;
	const int32 NumEdges = BakeGraphData.Edges.Num();
	for (int32 EdgeIdx = 0; EdgeIdx < NumEdges; ++EdgeIdx)
	{
		FRelativeBodyEdgeNodeData& EdgeNodeA = BakeGraphData.EdgeNodes[2*EdgeIdx+0];
		FRelativeBodyEdgeNodeData& EdgeNodeB = BakeGraphData.EdgeNodes[2*EdgeIdx+1];
		
		// TODO: We should just bake in this data now that we have the graph format (attribs or notify) all the way through
		// Support the possibility that we actually baked this stuff in
		if (EdgeNodeA.bPelvisOffsetAnchor || EdgeNodeB.bPelvisOffsetAnchor)
		{
			bAnyAnchors = true;
			break;
		}

		/*const int32 NodeIdxA = EdgeNodeA.NodeIndex;
		ensure(BakeGraphData.Nodes.IsValidIndex(NodeIdxA));
		
		// TODO: Look at body nodes as well (probably particularly floor constraints to start)
		//       depending on how quickly we get proper anim attrib plumbing
		const FRelativeBodyNodeData& NodeA = BakeGraphData.Nodes[NodeIdxA];
		if (!NodeA.bAttachBone)
		{
			continue;
		}

		const FName BoneName = NodeA.BoneName;
		const bool bAffectPelvis = Settings.CheckPropBones.ContainsByPredicate([&BoneName](const FPinBoneSettings& Pin) { return Pin.SourceBone.BoneName == BoneName; });

		EdgeNodeB.bPelvisOffsetAnchor = bAffectPelvis;
		bAnyAnchors |= bAffectPelvis;*/
	}
	
	return bAnyAnchors;
}

#if WITH_EDITOR

void FIKRetargetRelativePelvicMotionOp::UpdateFromAnimSequence(UAnimSequence* Sequence, float FrameTime)
{
	bValidBakeData = false;
	if (!IsEnabled() || !bIsInitialized)
	{
		return;
	}
	
	bValidBakeData = FRelativeBodyAttribDataLoader::LoadAttribDataFromSequence(BakeGraphData, BakeFrameData, 0, Sequence, FrameTime);
	
	// CacheNotifyData.UpdateAnimPlayhead(FrameTime);
	// CacheNotifyData.UpdateAnimSeqData(Sequence);
}

void FIKRetargetRelativePelvicMotionOp::DebugDraw(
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
	if (Settings.bDebugDrawInitAnchor)
	{
		const float ColorScale =  FMath::Clamp(static_cast<float>(Settings.InitialAnchorWeight), 0.0f, 1.0f);
		
		// Draw Source body pairs
		IKRigDebugRendering::DrawWireCube(InPDI, FTransform(DebugDrawInfo.SourceAnchor)* InSourceTransform, ColorScale*FLinearColor::Yellow, 2.f, 2.f);
		IKRigDebugRendering::DrawWireCube(InPDI, FTransform(DebugDrawInfo.TargetAnchor)* InComponentTransform, ColorScale*FLinearColor::Yellow, static_cast<float>(InComponentScale)*2.f, static_cast<float>(InComponentScale)*2.f);
		IKRigDebugRendering::DrawWireCube(InPDI, FTransform(DebugDrawInfo.TargetPelvisBeforeInit)* InComponentTransform, FLinearColor::Black, static_cast<float>(InComponentScale)*2.f, static_cast<float>(InComponentScale)*2.f);
		DrawDashedLine(InPDI, DebugDrawInfo.TargetPelvisBeforeInit, DebugDrawInfo.TargetAnchor, ColorScale*FLinearColor::Yellow, 2.f, SDPG_Foreground);
	}
	
	if (Settings.bDebugDrawBodyPairs)
	{
		// Draw Source body pairs
		DrawConstraintVerts(InPDI, InSourceTransform, 1.0, DebugDrawInfo.SourcePairVerts, false);

		// Draw target body pairs (Possibly with "full" retarget space display)
		DrawConstraintVerts(InPDI, InComponentTransform, InComponentScale, DebugDrawInfo.TargetPairVerts, false);
	}

	if (Settings.bDebugDrawPhysicsBodies)
	{
		// Baked mode has no real source-side geometry — SourceBodyInfo's shape/draw is a proportional
		// placeholder borrowed from the target body (see DebugDrawBodies). Runtime mode draws real
		// SourceVolume/TargetVolume shapes on both sides.
		DebugDrawBodies(InPDI, InSourceTransform, 1.0, DebugDrawInfo.SourceBodyInfo, bUseBakedData);
		DebugDrawBodies(InPDI, InComponentTransform, InComponentScale, DebugDrawInfo.TargetBodyInfo, bUseBakedData);
	}

	if (Settings.bDebugDrawRetargetVertAverages)
	{
		// Show retarget contribution average with offsets
		DrawConstraintSpaces(InPDI, InComponentTransform, InComponentScale, DebugDrawInfo.PairRetargetInfo);
	}

	if (Settings.bDebugDrawGoalContributions)
	{
		// Show pelvis target (and contribs)
		DrawSolverGoals(InPDI, InComponentTransform, InComponentScale, DebugDrawInfo.TargetGoals);
	}
}

void FIKRetargetRelativePelvicMotionOp::UpdateDebugInfo(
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
	const int32 SourcePelvisIdx = SourceSkel.FindBoneIndexByName(SourcePelvisBone);
	const int32 TargetPelvisIdx = TargetSkel.FindBoneIndexByName(TargetPelvisBone);
	if (SourcePelvisIdx != INDEX_NONE && TargetPelvisIdx != INDEX_NONE)
	{
		int32 PelvisNodeIdx = NodeFrameData.IndexOfByPredicate([TargetPelvisIdx](const FNodeTargetFrameData& Node){return Node.TargetSkelIndex == TargetPelvisIdx;});
	
		// Initial guess Pelivis position based on Anchor Point
		FRelativeBodyTransform SourcePelvisBodyTfm;
		FRelativeBodyTransform TargetPelvisBodyTfm;
		const FNodeTargetFrameData PelvisNodeData = NodeFrameData[PelvisNodeIdx];
		ComputeBodyTransform(SourcePelvisBodyTfm, PelvisNodeData.SourceOffsetTfm, SourcePose[SourcePelvisIdx], FQuat::Identity, SourceScale);
		ComputeBodyTransform(TargetPelvisBodyTfm, PelvisNodeData.TargetOffsetTfm, OutPoseOverlay[TargetPelvisIdx], PelvisNodeData.TargetDeltaRot);
		
		// Debug Info for Anchor Point
		DebugDrawInfo.SourceAnchor = ApplyBodyTransform(SourcePelvisBodyTfm, Settings.InitialAnchor);
		DebugDrawInfo.TargetAnchor = ApplyBodyTransform(TargetPelvisBodyTfm, Settings.InitialAnchor);
		DebugDrawInfo.TargetPelvisBeforeInit = OutPoseOverlay.GetBasePose()[TargetPelvisIdx].GetLocation();
	}

	// Make solve contribution info (deltas) relative to final goal location
	BuildSolverGoalDebugInfo(
		DebugDrawInfo.TargetGoals,
		SolveDeltas,
		FrameBoneConstraints,
		NodeTargetContainer,
		NodeFrameData,
		OutPoseOverlay);

	// Make source/target constraint info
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
}

void FIKRetargetRelativePelvicMotionOp::ResetDebugInfo()
{
	FScopeLock ScopeLock(&DebugDataMutex);
	DebugDrawInfo.SourceAnchor = FVector::ZeroVector;
	DebugDrawInfo.TargetAnchor = FVector::ZeroVector;
	DebugDrawInfo.TargetPelvisBeforeInit = FVector::ZeroVector;

	DebugDrawInfo.SourcePairVerts.Reset();
	DebugDrawInfo.TargetPairVerts.Reset();

	DebugDrawInfo.SourceBodyInfo.Reset();
	DebugDrawInfo.TargetBodyInfo.Reset();

	DebugDrawInfo.PairRetargetInfo.Reset();
	DebugDrawInfo.TargetGoals.Reset();
}

// NOTE: Only move-semantics are actually valid but we impl these so full op copy-from-template works
FIKRetargetRelativePelvicMotionOp::FStrongDebugCompHandle::FStrongDebugCompHandle(const FStrongDebugCompHandle&)
{}

FIKRetargetRelativePelvicMotionOp::FStrongDebugCompHandle& FIKRetargetRelativePelvicMotionOp::FStrongDebugCompHandle::operator=(const FStrongDebugCompHandle& Other)
{
	// This should never be called w/ non-null ref
	if (this != &Other)
	{
		MeshCompPtr.Reset();
	}
	return *this;
}

FIKRetargetRelativePelvicMotionOp::FStrongDebugCompHandle::~FStrongDebugCompHandle()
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

void FIKRetargetRelativePelvicMotionOp::SetupDebugAttachComponents()
{
	// Re-attach on the next HookupDebugAttachComponents call, since a reinit may have replaced/rebuilt some of these components
	bDebugAttachNeedsHookup = true;
	DebugAttachComponents.Reset();
	for (FPinBoneSettings& PinBone : Settings.CheckPropBones)
	{
		PinBone.AttachedComponent = nullptr;
	}
}

void FIKRetargetRelativePelvicMotionOp::HookupDebugAttachComponents(USkeletalMeshComponent& TargetMeshComponent)
{
	// Initialize/attach debug components after init/reinit
	if (bDebugAttachNeedsHookup)
	{
		DebugAttachComponents.SetNum(Settings.DebugPelvicAttachMeshes.Num());
		for (int32 DebugIdx = 0; DebugIdx < Settings.DebugPelvicAttachMeshes.Num(); ++DebugIdx)
		{
			USkeletalMesh* DebugMesh = Settings.DebugPelvicAttachMeshes[DebugIdx].SkeletalMesh;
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

			const FDebugPelvicAttachMesh& DebugSettings = Settings.DebugPelvicAttachMeshes[DebugIdx];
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
		if (!Settings.DebugPelvicAttachMeshes.IsValidIndex(DebugIdx))
		{
			continue;
		}
		
		const FName TargetPinBone = Settings.DebugPelvicAttachMeshes[DebugIdx].TargetBone.BoneName;
		if (TargetPinBone == NAME_None)
		{
			continue;
		}
		
		const int32 PinSettingsIdx = Settings.CheckPropBones.IndexOfByPredicate([this,TargetPinBone](const FPinBoneSettings& Pin){return (ApplyBodyMap(Pin.SourceBone.BoneName) == TargetPinBone);});
		if (PinSettingsIdx == INDEX_NONE)
		{
			continue;
		}

		Settings.CheckPropBones[PinSettingsIdx].AttachedComponent = DebugComponent;
	}
}

FCriticalSection FIKRetargetRelativePelvicMotionOp::DebugDataMutex;

#endif //WITH_EDITOR

#undef LOCTEXT_NAMESPACE
