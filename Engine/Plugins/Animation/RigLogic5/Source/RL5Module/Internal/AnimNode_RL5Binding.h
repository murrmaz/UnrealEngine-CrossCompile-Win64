// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreMinimal.h"
#include "AnimNode_RL5.h"
#include "BoneIndices.h"
#include "HAL/PlatformTime.h"
#include "Misc/Optional.h"
#include "RL5KeptAlive.h"
#include "RL5MeshMapping.h"
#include "RL5RigInstance.h"
#include "RL5SharedRig.h"
#include "Templates/SharedPointer.h"

#include <riglogic5/types/Status.h>

class FRL5Residency;
class UAnimInstance;
struct FPrimitiveSceneInfoData;
class USkeletalMesh;
struct FAnimInstanceProxy;
struct FBoneContainer;

// What a node holds of the rig it is bound to: the shared rig, the mesh's mapping, its own instance, and the outcome
// of its last bind.
struct FAnimNode_RL5::FBinding
{
	// A joint of the current LOD's mapping on a bone of the required-bones set, as the pose's write or read takes it: its
	// first Transform slot and its Written or Read attributes.
	struct FPoseJoint
	{
		FCompactPoseBoneIndex Bone;
		rl5::Slot Base;
		uint16 Attributes;
	};
	static_assert(sizeof(FPoseJoint) == 8, "the pose's write reads one 8-byte entry a joint");

	using EPassThrough = ERL5PassThrough;

	// The time and number of the steps a test measures, each summed since the binding was made.
	struct FEvaluationRecord
	{
		double CreateSeconds = 0.0;
		double RebindSeconds = 0.0;
		double CachePoseSeconds = 0.0;
		double SwapSeconds = 0.0;
		// The stages of an evaluation that wrote its outputs; one that retries at a resident LOD adds both fills and calls.
		double ReadInputsSeconds = 0.0;
		double EvaluateRigSeconds = 0.0;
		double WritePoseSeconds = 0.0;
		double WriteCurvesSeconds = 0.0;
		// The bound node's binds (FRL5BoundNode::NumBinds), taken into the copy the seam hands out: a bind writes no node.
		uint32 NumBinds = 0;
		// The bound node's looks at an unlatched mesh LOD (FRL5BoundNode::NumLatchLooks), taken as NumBinds is.
		uint32 NumLatchLooks = 0;
		// The evaluations that loaded the component's render time.
		uint32 NumRenderTimeLoads = 0;
		uint32 NumCreates = 0;
		uint32 NumRebinds = 0;
		uint32 NumCachePoses = 0;
		uint32 NumSwaps = 0;
		// The bound node's outcomes the node applied (ApplyBindOutcome).
		uint32 NumApplies = 0;
		// The evaluations that wrote their outputs, and what they wrote.
		uint32 NumEvaluations = 0;
		// Those of them whose rig LOD writes a curve: each enters the curve write and times it.
		uint32 NumCurveWrites = 0;
		uint64 NumWrittenJoints = 0;
		uint64 NumWrittenMorphTargetCurves = 0;
		uint64 NumWrittenAnimatedMapCurves = 0;
	};

	// What a node destroyed while bound lets go of: its own outcome, and BoundNode's through FRL5BoundNode::DropOutcome -
	// at once on the game thread, where no frame end's bind runs beside it and an engine-hosted node is destroyed; off it,
	// where a native host outside an anim instance or a test destroys one, at the frame end the push reaches, none where
	// no subsystem stands.
	~FBinding();

	// The updating thread, past the threshold behind the eviction delay: drops the instance, the rig and the mapping of the
	// node's copy, and stores the release (FRL5BoundNode::ReleasedAt) for the frame end its push reaches to publish.
	void ReleaseBinding(const FAnimInstanceProxy* Proxy);
	// BoundNode's outcome where its generation is another than AppliedGeneration, taken as the bind behind it once took it -
	// the holder's mapping alone under the outcome that stands, the instance kept, else ApplyOutcome; one mapped on another
	// bone layout than RequiredBones' is taken as PassThroughOnAnotherBoneLayout takes it. One relaxed load where it is
	// not, and no lock. At the head of the update and of the evaluation, ahead of its LOD test, and at the initialization,
	// each behind the engine's recalculation of RequiredBones. The one place the node takes a bind's outcome. A node neither
	// updated nor evaluated keeps its copy, and the rig it holds, until it is updated, evaluated or destroyed.
	void ApplyBindOutcome(const FBoneContainer& RequiredBones);
	void ApplyOutcome(FRL5BindOutcome NewOutcome);
	// Whether Of maps the bones of another layout than RequiredBones' - bound on a mesh swapped with no initialization -,
	// whose bone indices are another mesh's; where it does, the node's copy becomes Of with its mapping pending, the rig
	// and the holder's capture kept, and the evaluation passes the source pose through until a bind on the mesh of
	// RequiredBones is applied. From the node's CacheBones, on its copy, and from ApplyBindOutcome behind a generation
	// moved, on the outcome it takes: never a steady frame. A container with no reference skeleton evaluates nothing and
	// is judged by neither.
	bool PassThroughOnAnotherBoneLayout(const FRL5BindOutcome& Of, const FBoneContainer& RequiredBones);
	void LogOutcome(int32 Threshold) const;
	// RigLOD, the mapping's LOD of MeshLOD and no finer than EvictedBelowLOD, and its joints on RequiredBones. The highest
	// Transform slot of the joints listed, INDEX_NONE where none is. From the node's CacheBones and its evaluation, which the
	// engine runs one at a time on a node: no evaluation reads the lists while they are made.
	int32 CacheBoneIndices(const FBoneContainer& RequiredBones, FRL5MeshLOD MeshLOD);
	// The one guard of the evaluation's joint reads: the instance's lane stride 1, the listed joints' highest slot inside
	// the rig's Transform values and its lane 0 address inside the instance's. False behind it, or behind an instance's
	// refusal of the LOD, a defect each: the pose stays stale.
	bool CachePose(FAnimInstanceProxy* Proxy);
	// The instance of a bound binding, called where it holds none: the one place it is made, from the one call in the
	// evaluation.
	void MakeInstance();
	// Every joint with a written attribute at one of Of's mapping's rig LODs, on the required bones of the pose or not.
	static FString DescribeOutputs(const FRL5BindOutcome& Of, FRL5RigLOD LOD);

	template <typename FWrite>
	void ForTestRecord(FWrite&& Write)
	{
#if WITH_DEV_AUTOMATION_TESTS
		Write(TestRecord);
#else
		(void)Write;
#endif
	}

	// The cycles a step the test record times starts at; 0 where no record is kept.
	uint64 StartTestClock()
	{
		uint64 Cycles = 0;
		ForTestRecord([&Cycles](FEvaluationRecord&) { Cycles = FPlatformTime::Cycles64(); });
		return Cycles;
	}

	// The binding's for its life: listed in the residency it is bound under, moved by the bind to another.
	TSharedRef<FRL5BoundNode> BoundNode = MakeShared<FRL5BoundNode>();
	// The generation of BoundNode's outcome this node last applied.
	uint32 AppliedGeneration = 0;
	// The component's render time the evaluation last loaded while BoundNode's mesh LOD was not latched; unset by the
	// initialization. The node's own: its evaluating thread and its initialization.
	TOptional<float> LastSeenRenderTime;
	// The scene data of the component, where the renderer records its draws, set by the initialization; null where it
	// found none. The component outlives the node: it is the outer of the node's anim instance. Taken there, not from the
	// proxy, whose objects an evaluation may run with cleared.
	const FPrimitiveSceneInfoData* SceneInfoData = nullptr;
	// The copy of BoundNode's outcome the node evaluates through alone, taken by ApplyBindOutcome or by its release past the
	// threshold; its mapping made pending by PassThroughOnAnotherBoneLayout.
	FRL5BindOutcome Outcome;
	// Made by the first evaluation behind a bind, never by a bind: the game thread makes no instance, and a steady
	// evaluation allocates nothing.
	TUniquePtr<FRL5RigInstance> Instance;
	// The written joints in passes: a bone's first joint in the first pass, its second in the next, and so on, each pass
	// ordered by Attributes, so they stand in runs of one mask, and a bone two joints write takes them in the mapping's
	// order, so the pose is the mapping's order's.
	TArray<FPoseJoint> Outputs;
	// FRL5MeshMapping::CacheRunEnds' of Outputs, made behind Outputs' sort alone and reset with it: the write walks it.
	TArray<int32> OutputRunEnds;
	// Ordered by Attributes, stable, so they stand in runs of one mask.
	TArray<FPoseJoint> Inputs;
	// FRL5MeshMapping::CacheRunEnds' of Inputs, made behind Inputs' sort alone and reset with it: the read walks it.
	TArray<int32> InputRunEnds;
	// CacheBoneIndices' scratch, kept so a stale pose's cache allocates nothing once grown. By compact bone: its written
	// joints met so far, the pass of the next one.
	TArray<int32> NumWrittenOnBone;
	// A written joint keyed by its pass above its mask.
	TArray<TPair<uint64, FPoseJoint>> OrderedOutputs;
	FRL5RigLOD RigLOD;
	// The first rig LOD the rig held resident where an evaluation found RigLOD retired; 0 otherwise.
	FRL5RigLOD EvictedBelowLOD;
	bool bPoseStale = true;
	bool bOutcomeLogged = true;
	bool bAdditiveLogged = false;
#if WITH_DEV_AUTOMATION_TESTS
	FEvaluationRecord TestRecord;
#endif
};
