// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.
#pragma once

#include "Math/Transform.h"
#include "RelativeBodyAnimAttributes.h"
#include "RelativeBodyVolumeShape.h"

#include "RelativeConstraintTypes.generated.h"

// Forward type declarations
class FPoseOverlay;
class FRelativeNodeTargetContainer;
struct FEdgeTargetFrameData;
struct FOneEuroFilterSettings;
struct FNodeTargetFrameData;
struct FNodeTargetDeltaData;
struct FRelativeBodyFrameData;
struct FRelativeBodyGraphData;

UENUM(BlueprintType)
enum class EDistanceWeightMode : uint8
{
	// Constant   UMETA(DisplayName = "Constant"),
	Linear     UMETA(DisplayName = "Linear"),
	Quadratic  UMETA(DisplayName = "Quadratic"),
	Cubic      UMETA(DisplayName = "Cubic"),
	Quartic    UMETA(DisplayName = "Quartic"),
	// Quintic    UMETA(DisplayName = "Quintic")
};

// filter a vector over time using directly passed velocity smoothed estimator (instead of derivative estimator)
struct FOneEuroDirectVelocityFilter
{
	FVector Update(const FVector& InValue, const FVector& InVelocity, const double InDeltaTime, const FOneEuroFilterSettings& InSettings);

	void Reset(const FVector& InValue)
	{
		PrevValue = InValue;
		PrevVelocity = FVector::ZeroVector;
		bIsFirstRun = false;
	}

	void Reset() { bIsFirstRun = true; }

	static FVector AlphaFromHz(const double InDeltaTime, const FVector& InFreqCutoffHz);

	static double ClampDeltaTime(const double InDeltaTime);

	static double ClampFreqToFramerate(const double InHz, const double InDeltaTime);

private:
	
	FVector PrevValue = FVector::ZeroVector;
	FVector PrevVelocity = FVector::ZeroVector;
	bool bIsFirstRun = true;
};

// Settings for computing pair constraints from source distance info
struct FRelativeConstraintComputeParams
{
	// Collect extra debug data for dbg display (only checked/used in WITH_EDITOR)
	bool bWriteDebugData = false;
	
	// Ignore source scale (in op stack) when computing distance weights for
	bool bIgnoreSourceScale = true;
	
	// Falloff speed (power) of stepdown in distance->weight mapping
	EDistanceWeightMode DistanceMode = EDistanceWeightMode::Quadratic;
	// Maximum distance threshold (d > thresh => weight = 0)
	double DistanceThreshold = 70.0;
	// Half-point proportion relative to distance threshold (d = thresh*half => weight = 0.5)
	double DistHalfPointLambda = 0.15;
	
	// Feasibility length bias (+ bias towards original chain setup, - allow more chain stretching)
	double FeasibilityLengthBias = 0.0;
	
	// Interpolation alpha for spring constraint (should always be 0.5 for now)
	double RetargetSpringAlpha = 0.5;
	
	// Maximum distance from floor to start weighting by floor constraints
	double FloorThreshold = 50.0;
	// Multiplier on floor constraint weight
	double FloorConstraintAmplifier = 10.0;
	
	// Dynamic floor info for floor constraint handling
	FQuat FloorOrientation = FQuat::Identity;
	FVector FloorOffset = FVector::ZeroVector;
	
	// Floor planting rate (towards predictor)
	double FloorPlantingDeltaRate = 1.0;
	// Floor planting weight multiplier (relative to floor weight)
	double FloorPlantingWeightScale = 1.0;
	// How much to weight source vs. target floor heights when anchoring plants
	double SourcePlantWeightBlend = 0.0;
};

// Settings for amplifying some weights to keep e.g. hands on props
struct FRelativeConstraintAmplifyParams
{
	// Source distance threshold we consider "close" to start amplifying 
	double AmplifyCloseThreshold = 5.0;
	// Source distance below which max amplification will happen
	double AmplifyCloseDistance = 3.0;
	// Max amplification multiplier
	double AmplifyScale = 6.0;
	// Manual blend for importance weight
	double BlendAlpha = 1.0;
};

// Solver tuning, generally pulled from op settings
struct FRelativeConstraintSolverParams
{
	// Weighting parameters:
	// Blend Weight scaling (used to "normalize" across multiple pairs weighting) before saturation
	double BlendWeightScaleFactor = 1.0;
	
	// Regularization (stability) parameters:
	// Standard regularization per-target
	double BaseRegularization = 0.001;
	// Regularization for attach targets (props)
	double AttachRegularization = 0.001;
	
	// Attach scale solve parameters:
	// Per-frame scale change limit ratio (LearningRate * Scale), per 30 fps frame (scaled by DampingStepScale)
	double AttachScaleLearningRate = 0.001;
	// Max (total) distance +/- from base pin-bone scale factor [BaseAttachScale - BaseAttachScale * AttachScaleMaxRange, BaseAttachScale + BaseAttachScale * AttachScaleMaxRange]
	double AttachScaleMaxRange = 0.25;
	// Scale solver regularization
	double AttachScaleRegularization = 500.0;
	
	// Attach bone motion damping parameters:
	// Per-frame attach bone base+adaptive motion limit relative to source velocity: MotionRate * (1 + SourceVel)
	double AttachDampingMotionRate = 0.1;
	// Per-frame attach bone base+adaptive limit from accumulated delta: DampingRange * (1 + AccumDelta)
	double AttachDampingRange = 0.25;
	// The per-frame limits above are tuned at 30 fps: scale for this frame's length (DeltaTime * 30) so they limit motion per second
	double DampingStepScale = 1.0;
};

// Solver/Constraint builder context (ref graph/frame data needed for most computations)
struct FRelativeConstraintsContext
{
	// Global pose of source bones
	const TArray<FTransform>& SourcePose;
	// Global (mutable) pose of target bones 
	FPoseOverlay& TargetPose;
	
	// Constraint pair graph info
	const FRelativeBodyGraphData& GraphData;
	// Per-frame pair verts (baked or computed)
	const FRelativeBodyFrameData& BodyData;
	
	// Per-frame (or static) Node target container
	const FRelativeNodeTargetContainer& TargetContainer;
	// Per-frame (or static) Node source->target info
	const TArray<FNodeTargetFrameData>& NodeData;
	// Per-frame (or static) Edge info (user edge weights)
	const TArray<FEdgeTargetFrameData>& EdgeData;
	// Per-frame Node delta data (history)
	TArray<FNodeTargetDeltaData>& DeltaData;
};


// TODO: Make generalized weight setup in attribute graph (vector) 
// NOTE: For generalized planar constraint types (would have to make fully-coupled matrix)

// Per-edge/node constraints to be applied to targets in solver
struct FSolverNodeConstraint
{
	// Weight of constraint
	double Weight = 0.0;
	// Constraint feasibility alpha from a -> b on [0,1]
	// TODO: Feasibility not currently used as part of solve (need to compute bidirectional and apply in matrix)
	double Feasibility = 0.5;
	// Projection of weight onto dimensions (e.g. planar constraints)
	FVector WeightVec = FVector::ZeroVector;
	// Radial vector from body origin to edge (in direction of constraint) 
	FVector Radial = FVector::ZeroVector;
	// Constraint desired offset
	FVector Offset = FVector::ZeroVector;
	
	// Should amplify relative weight (force close contacts)
	bool bAmplifyCloseWeight = false;
	// Source distance (for use in determining amplification)
	double SourceDist = -1.0;
	
#if WITH_EDITOR
	// Store debug/diganostic info w/ edges when in editor
	
	// Pair space data (source/target relationship)
	// Base weight (before amplification, etc.)
	double DbgBaseWeight = 0.0;
	// Bone-space source vert position
	FVector DbgSourcePosA_A = FVector::ZeroVector;
	// Bone-space target vert position
	FVector DbgTargetPosA_A = FVector::ZeroVector;
	// Bone-space (opposite) target vert position
	FVector DbgTargetPosB_A = FVector::ZeroVector;
	
	// Feasibility data (target length feasibility) 
	// Full-range offset vector (if feasibility = 1)
	FVector DbgOffsetVec = FVector::ZeroVector;
	// Feasible alpha for this direction
	double DbgFeasibilityAlpha = 1.0;
	// Feasible range (alpha should be clamped here)
	FDoubleInterval DbgFeasibleRange = {0.0,1.0};
#endif //WITH_EDITOR
};

// Per-node floor outputs of the pair constraint computation (indexed by node), handed on to later stages
struct FNodeFloorResult
{
	// Floor planting weight (anchor update alpha), only set for planted floor edges
	double PlantWeight = 0.0;
	// Weight of the node's floor constraint (0 if it has none)
	double ConstraintWeight = 0.0;
	// Lowest point of the node on the floor edge, in body-local space (only valid if ConstraintWeight is non-zero)
	FVector3f LocalLowestPoint = FVector3f::ZeroVector;
};

// Per-target solve results
struct FRelativeConstraintSolveResult
{
	// Per-dim blend weighting [0,1]
	FVector BlendWeight = FVector::ZeroVector;
	// Position update vector
	FVector PositionDelta = FVector::ZeroVector;
	// Scale (additive) update
	double ScaleDelta = 0.0;
};

// Resolved node data, source/target skel mesh info for constraint building
struct FNodeTargetFrameData
{
	// Source skeleton index of node
	int32 SourceSkelIndex = INDEX_NONE;
	// Target skeleton index of node
	int32 TargetSkelIndex = INDEX_NONE;
	
	// Source offset transform (e.g. body/ellipsoid) for node in source
	FTransform SourceOffsetTfm = FTransform::Identity;
	// Target offset transform (e.g. body/ellipsoid) for node in target
	FTransform TargetOffsetTfm = FTransform::Identity;
	// Source->Target ref transform delta
	FQuat TargetDeltaRot = FQuat::Identity;
	
	// Start skel index for target chain
	int32 ChainStartBoneIndex = INDEX_NONE;
	// Length start->effector of chain
	double ChainLength = 0.0;
	
	// Base scale (setting) for attach bones
	double BaseAttachScale = 1.0;
	
	// TODO: Remove when we stop stripping source scale
	// Source bone scale
	double SourceBoneScale = 1.0;
	
	// Weight (always 1 for bake, can change for runtime)
	double Weight = 1.0;

	// Body-body intersect push-out weight modifier (remapped from settings by bone name, same as Weight)
	double PushOutWeight = 1.0;

	// Index into RuntimeGraphData.Nodes for this node, resolved by bone name when using baked data
	// (see SetupNodeFrameData). BaseSourceNodeVolumes is only ever built against the runtime graph's
	// node order (InitializeRuntimeVolumes), so lookups into it must go through this, not NodeIdx directly.
	int32 RuntimeNodeIdx = INDEX_NONE;

	// Node is fixed (if solve frame will treat node as fixed)
	uint8 bIsFixed : 1 = true;
	// Whether to maintain AccumDeltaPos for this node
	uint8 bAccumulateDelta : 1 = false;
	// Whether to apply damping clamp in the solver for this node
	uint8 bIsDamped : 1 = false;
};

// Resolved edge data, currently used for user-edited effector edge-weight linkup
struct FEdgeTargetFrameData
{
	// EdgeIndex
	int32 EdgeIdx = INDEX_NONE;
	// Runtime defined edge-weight
	double Weight = 1.0;
	// Runtime constraint-type (can override plane for floor planting) 
	ERelativeBodyNodeConstraintType ConstraintType = ERelativeBodyNodeConstraintType::Full;
	// Is this a baked edge
	uint8 bIsBaked : 1 = false;
	// Collision delta used for push out
	double SourceCollisionDelta = 0.0;
	// Correction offset for source-distance when smoothmin might give artificially small values
	double SourceDistanceOffset = 0.0;
};

// Holds per-node (mostly target) data we keep around between frames
struct FNodeTargetDeltaData
{
	// Previous frame source location for velocity computations
	FVector PrevSourceLocation = FVector::ZeroVector;
	
	// Previous frame source rotation for pair velocity computations
	FQuat PrevSourceRotation = FQuat::Identity;

	// Previous frame target location for delta/velocity plant matching
	FVector PrevTargetLocation = FVector::ZeroVector;
	
	// Estimated planting anchor point
	FVector AnchorLocation = FVector::ZeroVector;
	
	// TODO: It would be more convenient if we returned/used deltas for intersect pushout
	// Intersect delta use for intersection push smoothing/dead-blending
	FVector PrevIntersectDelta = FVector::ZeroVector;

	// Separate pushout accumulator for damped props
	FVector AccumPushOutPos = FVector::ZeroVector;

	// Integrated delta over position (for maintaining global deltas and damping): solve deltas only
	FVector AccumDeltaPos = FVector::ZeroVector;
	
	// Integrated delta over attach scales (accumulated scale diff from base)
	double AccumDeltaScale = 0.0;
};

// Holds per-edgenode data between frames (currently the 1-euro filters for runtime smoothing)
struct FEdgeNodeDeltaData
{
	FOneEuroDirectVelocityFilter PairPointFilters;
};

struct FTargetEffectPair
{
	int32 TargetIdx = INDEX_NONE;
	int32 EdgeNodeIdx = INDEX_NONE;
};

// Container for relative body target references and graph effects
// NOTE: This is heavily coupled to the relative constraints static graph structure
//
// Edges with at least one target effect are the "active edges", numbered in ascending edge order (ActiveEdgeIdx).
// Each has two sides, ActiveEdgeNodeIdx = 2*ActiveEdgeIdx + side, the compact counterpart of EdgeNodeIdx = 2*EdgeIdx + side
// (so ActiveEdgeNodeIdx^1 is the partner side, same as EdgeNodeIdx^1). The target effect lists hold ActiveEdgeNodeIdx values.
// These are numbered when the effects are added and don't change within a frame (disabling an edge only sets a bit).
// NOTE: They are frame-local, only use them to index per-frame data, never state that persists across frames.
class FRelativeNodeTargetContainer
{
public:
	// Range-for over the ActiveEdgeIdx of active edges that have not been disabled (ascending edge order)
	// NOTE: Disabling only sets a bit (nothing moves), so disabling the edge being visited (or a later one) mid-loop is fine, the loop skips it
	class FActiveEdgeRange
	{
	public:
		class FIterator
		{
		public:
			FIterator(const TArray<int32>& InEdges, const TBitArray<>& InEnabled, int32 InPos)
				: ActiveEdges(InEdges), bEnabled(InEnabled), Pos(InPos)
			{
				SkipDisabled();
			}

			int32 operator*() const { return Pos; }
			FIterator& operator++(){ ++Pos; SkipDisabled(); return *this; }
			bool operator!=(const FIterator& Other) const { return Pos != Other.Pos; }

		private:
			void SkipDisabled()
			{
				for (; Pos < ActiveEdges.Num() && !bEnabled[Pos]; ++Pos){}
			}

			const TArray<int32>& ActiveEdges;
			const TBitArray<>& bEnabled;
			int32 Pos;
		};

		FActiveEdgeRange(const TArray<int32>& InEdges, const TBitArray<>& InEnabled)
		: ActiveEdges(InEdges), bEnabled(InEnabled) {}

		FIterator begin() const { return FIterator(ActiveEdges, bEnabled, 0); }
		FIterator end() const { return FIterator(ActiveEdges, bEnabled, ActiveEdges.Num()); }

	private:
		const TArray<int32>& ActiveEdges;
		const TBitArray<>& bEnabled;
	};

	// Clear all container data (reset per-frame)
	void Reset(int32 NumNodes);

	// Number of targets in container
	int32 NumTargets() const;

	// Add target by node index
	void AddTarget(int32 NodeIdx, FName BoneName, int32 GoalIdx);
	// Add all effects for targets and number the active edges (NOTE: Only add after all targets created)
	void AddTargetEffects(int32 NumEdgeNodes, const TArray<FTargetEffectPair>& EffectPairs);

	int32 NumActiveEdges() const;
	// Live (non-disabled) active edges, ascending edge order
	FActiveEdgeRange GetActiveEdges() const { return FActiveEdgeRange(ActiveEdges, bEnabledActiveEdges); }
	// Disable edge for the rest of the frame (keeps its effects, it's just skipped by ActiveEdges())
	void DisableEdge(int32 ActiveEdgeIdx);

	// Graph edge index of active edge
	int32 GetEdgeIdx(int32 ActiveEdgeIdx) const;
	// Get other side of active edgenode idx
	int32 GetOtherActiveEdgeNodeIdx(int32 ActiveEdgeNodeIdx) const;
	// Get edgenode from active edgenode idx
	int32 GetEdgeNodeIdx(int32 ActiveEdgeNodeIdx) const;

	// Find target index from node idx
	int32 FindTargetIndex(int32 NodeIdx) const;
	// Find target w/ specified bone
	int32 FindTargetByBone(FName BoneName) const;
	
	// Get NodeIdx from target idx
	int32 GetNodeIndex(int32 TargetIdx) const;
	// Get bone name from target
	FName GetBoneName(int32 TargetIdx) const;
	// TODO: More generalized (virtual) goal/bone setup 
	// Get IKGoal index (into IKGoal container) INDEX_NONE => bone target
	int32 GetGoalIndex(int32 TargetIdx) const;

	// Target effect ActiveEdgeNodeIdx
	TConstArrayView<int32> GetEffectActiveEdgeNodes(int32 TargetIdx) const;

private:
	// Internal struct holding target info
	// NOTE: Target effect arrays separated out in case we want to CSR encode
	struct FConstraintTargetData
	{
		// Graph node corresponding to this target
		int32 NodeIdx = INDEX_NONE;
		// Bone corresponding to this target
		FName BoneName = NAME_None;
		// IKGoal (in local IKGoals container) index the target affects INDEX_NONE if attach bone 
		int32 GoalIdx = INDEX_NONE;
	};
	
	// Target data
	TArray<FConstraintTargetData> Targets;
	
	// EdgeIdx of each active edge (ascending), position in this list is the ActiveEdgeIdx
	TArray<int32> ActiveEdges;
	// Same size as active edges array, set if enabled
	TBitArray<> bEnabledActiveEdges;

	// Effect ActiveEdgeNodeIdx for all targets (flat CSR compressed for locality)
	TArray<int32> TargetEffectOffsets;
	TArray<int32> TargetEffectActiveEdgeNodeCSR;
};

// Simplistic single-pass CSR for runtime/pin volumes
// NOTE: This MUST add in-order of increasing node idx (not checked)
class FRelativeNodeVolumesContainer
{
public:
	int32 NodeVolumeCount(int32 NodeIdx) const
	{
		if (!NodeOffsets.IsValidIndex(NodeIdx) || !NodeOffsets.IsValidIndex(NodeIdx+1))
		{
			return 0;
		}
		
		return NodeOffsets[NodeIdx+1] - NodeOffsets[NodeIdx];
	}
	
	TConstArrayView<FRelativeBodyVolumeShape> GetNodeVolumes(int32 NodeIdx) const
	{
		if (!NodeOffsets.IsValidIndex(NodeIdx) || !NodeOffsets.IsValidIndex(NodeIdx+1))
		{
			return TConstArrayView<FRelativeBodyVolumeShape>();
		}
		
		const int32 StartIdx = NodeOffsets[NodeIdx];
		const int32 EndIdx = NodeOffsets[NodeIdx + 1];
		return TConstArrayView<FRelativeBodyVolumeShape>(NodeVolumes.GetData() + StartIdx, EndIdx - StartIdx);
	}
	
	void Reset(int32 NumNodes, int32 GuessElems)
	{
		NodeOffsets.Reset(NumNodes+1);
		NodeOffsets.Add(0);
		// TODO: Can arbitrarily pad guess a little if we think it's going to be low
		NodeVolumes.Reset(GuessElems);
	}
	
	void AddNode()
	{
		const int32 LastOffset = NodeOffsets.Last();
		NodeOffsets.Add(LastOffset);
	}
	
	void AddNodeElem(const FRelativeBodyVolumeShape& VolumeEntry)
	{
		ensure(NodeOffsets.Num() > 0);
		NodeVolumes.Add(VolumeEntry);
		NodeOffsets.Last() += 1;
	}
	
private:
	TArray<int32> NodeOffsets;
	TArray<FRelativeBodyVolumeShape> NodeVolumes;
};

