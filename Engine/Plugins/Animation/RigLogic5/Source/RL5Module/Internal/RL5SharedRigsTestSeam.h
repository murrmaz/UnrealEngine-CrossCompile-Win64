// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#if WITH_DEV_AUTOMATION_TESTS

#include "CoreMinimal.h"
#include "AnimNode_RL5.h"
#include "AnimNode_RL5Binding.h"
#include "Misc/Optional.h"
#include "RL5MeshMapping.h"
#include "RL5Residency.h"
#include "RL5SharedRig.h"
#include "Tasks/Task.h"
#include "Templates/SharedPointer.h"

#include <riglogic5/riglogic/CompiledUnits.h>

class FDNA3LockedImage;
class FRL5RigInstance;
class FRL5RigLogic;
class UDNA3Asset;
class URL5SharedRigs;

// The tests' way to what the engine's broadcasts reach in URL5SharedRigs and to the moves only a frame end may
// make: every handle it hands out is MakeFrameEnd's, under the same count of worlds inside their tick. A NowSeconds it
// is handed stands for both of FRL5Residency::Advance's clocks, so one test time moves the eviction and retry delays.
struct RL5MODULE_API FRL5SharedRigsTestSeam
{
	static uint32 GetNumPlanCallsOnTheGameThread(const FRL5RigLogic& Rig);
	static uint32 GetNumMappingsCreatedOnTheGameThread(const FRL5RigLogic& Rig);
	// Shared by the rig and what its release hands: read behind FRL5Residency::WaitForReleases.
	static TSharedRef<const FRL5ReleaseCounts> GetTestRecord(const FRL5SharedRig& Rig);
	static const FRL5Residency::FStepRecord& GetStepRecord(const FRL5Residency& Residency);
	// The asset's rig as a caller that is no node takes it: mesh LOD 0 reported, the task and its reads waited for and taken (a
	// streamed image advanced until it moves no more: an arrival completes at a frame's end, not here). Blocks; an empty
	// record for an asset that hands out no image.
	static FRL5RigResult TakeRig(URL5SharedRigs& Rigs, UDNA3Asset& Asset);
	// URL5SharedRigs::GetResidency as a build without the editor asks it: no running platform names a floating point type.
	static TSharedPtr<FRL5Residency> GetResidencyWithoutAnEditor(URL5SharedRigs& Rigs, UDNA3Asset& Asset);
	// The binds of a frame end ahead of its walk, as URL5SharedRigs::AdvanceFrameEnd makes them, then
	// URL5SharedRigs::AdvanceResidencies with no FRL5FrameEnd, so no rig that stands changes, and no sample or steady
	// test: the end of the ones pending release that are due, then FRL5Residency::Advance of every residency listed due.
	static void Advance(URL5SharedRigs& Rigs, double NowSeconds);
	static const FRL5RigInstance* GetRigInstance(const FAnimNode_RL5& Node);
	static bool HasBinding(const FAnimNode_RL5& Node);
	// The streaming state the residency the node is bound under reads in place of every mesh its rig holds, unset: the
	// meshes' own again. False for a node bound under none. Called on a value of the seam:
	// FRL5SharedRigsTestSeam().SetStreamingState(Node, State).
	bool SetStreamingState(FAnimNode_RL5& Node, TOptional<FRL5MeshStreamingState> State) const;
	// Whether the next frame end binds the node's bound node for a rebind asked; false for a node with no binding.
	static bool IsRebindDue(const FAnimNode_RL5& Node);
	// The rig the node's bound node's outcome holds, not the node's own copy; null for a node with no binding or a bound node
	// holding none. A raw pointer: the read adds no reference.
	static const FRL5SharedRig* GetBoundNodeRig(const FAnimNode_RL5& Node);
	// The node's bound node's last stamp (FRL5BoundNode::LastUpdatedSeconds); unset for a node with no binding.
	static TOptional<double> GetLastUpdatedSeconds(const FAnimNode_RL5& Node);
	static FAnimNode_RL5::FBinding::FEvaluationRecord GetEvaluationRecord(const FAnimNode_RL5& Node);
	// The engine subsystem's frame end's binds alone, as URL5SharedRigs::AdvanceFrameEnd makes them: the queue drained,
	// each bound node due looked at or bound, no evaluation joined; no walk, no sample, no OnEndFrame: the
	// binds a node's next update or evaluation applies. Game thread.
	static void BindAtFrameEnd();
	// BindAtFrameEnd's two steps apart: URL5SharedRigs::DrainBoundNodes, then URL5SharedRigs::BindDrained under a frame end
	// number of its own, one frame end's binds. Game thread.
	static void DrainBoundNodes();
	static void BindDrained();
	// The binds the frame ends made.
	static uint32 GetNumFrameEndBinds(const URL5SharedRigs& Rigs);
	static const FRL5MeshMappingSummary& GetSummary(const FRL5MeshMapping& Mapping);
	static const FRL5MeshMapping::FIndexedCurve& GetControlCurves(const FRL5MeshMapping& Mapping);
	static const FRL5MeshMapping::FIndexedCurve& GetMaskCurves(const FRL5MeshMapping& Mapping);
	// What a node's Bind or evaluation lets go of Rig's.
	static void LetGo(const FRL5SharedRig& Rig, TSharedPtr<const FRL5MeshCapture>&& Mesh, TSharedPtr<const FRL5MeshMapping>&& Mapping);
	// FRL5Residency::FStepRecord::NumRebindsAsked.
	static uint32 GetNumRebindsAsked(const FRL5Residency& Residency);
	// The frame's end of one residency: its Advance, then the frame end's own step, OnEndFrame, as
	// URL5SharedRigs::AdvanceFrameEnd makes them; whether the Advance moved. An Advance alone leaves the frame's report
	// standing. Gate: the Advance's, the test's to trigger.
	static bool EndFrame(FRL5Residency& Residency, double NowSeconds, const FRL5FrameEnd* FrameEnd = nullptr, TOptional<UE::Tasks::FTaskEvent>* Gate = nullptr);
	// The frame end's own step alone, as URL5SharedRigs::AdvanceFrameEnd takes it behind its walk.
	static void OnEndFrame(FRL5Residency& Residency, double NowSeconds);
	// The last Advance's sample: the finest mesh LOD in use, INDEX_NONE where none is.
	static int32 GetFinestLODAlive(const FRL5Residency& Residency);
	// Whether a LOD is reported or in use, as FRL5Residency::Finish reads it: FRL5KeptAlive::IsEmpty false.
	static bool IsLODReportedOrInUse(const FRL5Residency& Residency);
	static int32 GetNumComponents(const FRL5Residency& Residency);
	static int32 GetNumBoundNodes(const FRL5Residency& Residency);
	static TArray<TWeakPtr<const FRL5MeshCapture>> GetClaimedCaptures(const FRL5Residency& Residency);
	static bool IsRigTaken(const FRL5Residency& Residency);
	static EDNA3ResidencyPolicy GetPolicy(const FRL5Residency& Residency);
	static EDNA3EvictionPolicy GetEviction(const FRL5Residency& Residency);
	static EDNA3ReadAheadPolicy GetReadAhead(const FRL5Residency& Residency);
	static rl5::UnitRepresentation GetRepresentation(const FRL5Residency& Residency);
	// What the residency's release and destruction run on an ended task's result, under FrameEnd (null: none).
	static void ReleaseCompletedTask(FRL5Residency& Residency, const FRL5FrameEnd* FrameEnd);
	static int32 GetNumLiveHolders(const FRL5SharedRig& Rig);
	static TOptional<FRL5FrameEnd> MakeFrameEnd(const URL5SharedRigs& Rigs);
	static void AdvanceFrameEnd(URL5SharedRigs& Rigs, double NowSeconds);
	static void OnEndFrame(URL5SharedRigs& Rigs);
	static void OnWorldTickStart(URL5SharedRigs& Rigs);
	static void OnWorldTickEnd(URL5SharedRigs& Rigs);
	static FRL5RigLogic* GetRigLogic(FRL5Residency& Residency, const FRL5FrameEnd& FrameEnd);
	// Of every live holder of the rig.
	static bool LaunchMapPass(FRL5Residency& Residency, uint32 FirstLOD);
	static const FRL5RigNames* GetNames(const FRL5SharedRig& Rig);
	// The rig's non-const face in any state of its residency: a test acting as another arrival's sync point.
	static FRL5RigLogic& GetRigLogicOf(FRL5Residency& Residency, const FRL5FrameEnd& FrameEnd);
	static uint32 GetNumResidencyLookups(const URL5SharedRigs& Rigs);
	static uint32 GetNumGatesTriggered(const URL5SharedRigs& Rigs);
	// The frame ends that walked the residencies.
	static uint32 GetNumWalks(const URL5SharedRigs& Rigs);
	// The residencies the walks visited, an Advance each.
	static uint32 GetNumVisits(const URL5SharedRigs& Rigs);
	static uint32 GetNumBoundNodesDrained(const URL5SharedRigs& Rigs);
	// FRL5BoundNode::MarkRebindDue of the node's bound node, from the calling thread; false for a node with no binding.
	static bool MarkRebindDue(const FAnimNode_RL5& Node);
	static uint32 GetNumTaskWaitsOnTheGameThread(const FRL5Residency& Residency);
	// FRL5Residency::IsQuiet and GetNextRetrySeconds: whether a frame end lists the residency behind its visit.
	static bool IsQuiet(const FRL5Residency& Residency, double WallSeconds);
	static double GetNextRetrySeconds(const FRL5Residency& Residency);
	// Its fetches issued on a worker, as a cooked game's are; in the editor they are issued on the game thread.
	static void IssueOnAWorker(FRL5Residency& Residency);
	// The next launch's first task held until Held is triggered: the issue of its fetch, or the task itself where it
	// fetches nothing.
	static void HoldTheNextLaunch(FRL5Residency& Residency, const UE::Tasks::FTaskEvent& Held);
	// Returns once the last issue task launched has ended, polled alone - a wait may run it on the game thread -: what its
	// byte source recorded is the game thread's from then. Thirty seconds at most.
	static void WaitForTheIssue(const FRL5Residency& Residency);
	// The locked image the residency's ended task hands back, read ahead of the take: an ended task's result is the game
	// thread's. Between a task behind a fetch and its take no other locked image is to be had.
	static const FDNA3LockedImage& GetLockedOfTheEndedTask(FRL5Residency& Residency);
	// The arrival the residency's ended task hands back, read as its locked image is; null for a task of no arrival.
	static const FRL5ResidencyUpdate* GetArrivalOfTheEndedTask(FRL5Residency& Residency);
	// The bound node's mapping replaced by a copy whose joints at the node's rig LOD Rewrite rewrites, its pose stale: the
	// next evaluation caches its pose from the copy. A Base past the rig's values is the one state the cached pose's guard
	// refuses. False for a node holding no mapping or none at its rig LOD.
	static bool RewriteTheBoundJoints(FAnimNode_RL5& Node, TFunctionRef<void(TArray<FRL5JointMapping>& Joints)> Rewrite);
#if WITH_EDITOR
	// What Deinitialize and Initialize do to the module's compiling manager; a test that lets go of it takes it again
	// ahead of its end.
	static void LetGoOfCompilingManager(URL5SharedRigs& Rigs);
	static void TakeCompilingManager(URL5SharedRigs& Rigs);
#endif
};

#endif
