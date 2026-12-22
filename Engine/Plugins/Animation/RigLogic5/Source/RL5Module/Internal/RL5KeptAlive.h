// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreMinimal.h"
#include "Containers/Set.h"
#include "DNA3RigLODs.h"
#include "Misc/Optional.h"
#include "Streaming/StreamableRenderResourceState.h"
#include "Templates/Function.h"
#include "Templates/SharedPointer.h"
#include "UObject/WeakObjectPtr.h"

class USkeletalMeshComponent;
struct FRL5BoundNode;

// A skeletal mesh's LOD, as a node reports it.
struct FRL5MeshLOD
{
	int32 Value = 0;
};

// A LOD of the rig, below the rig's number of LODs.
struct FRL5RigLOD
{
	uint32 Value = 0;
};

// The rig LOD MeshLOD is evaluated at under LODLimit, a limit held to the rig: a negative mesh LOD as 0, by
// FDNA3LODLimit::EvaluatedLODOf.
RL5MODULE_API FRL5RigLOD ToRigLOD(FRL5MeshLOD MeshLOD, const FDNA3LODLimit& LODLimit);

// A skeletal mesh's streaming state by the asset's LOD index: the finest LOD the engine asked for and the finest resident.
struct FRL5MeshStreamingState
{
	FRL5MeshLOD RequestedFirstLOD;
	FRL5MeshLOD ResidentFirstLOD;
};

// State by the asset's LOD index, unset where it is not valid. The state counts LODs from the coarsest:
// LODCountToAssetFirstLODIdx makes a number of them the asset's index of the finest, AssetLODBias + MaxNumLODs less the
// number - the asset's LODs a cook left out of the render resource counted -, the engine's arithmetic used as it stands.
RL5MODULE_API TOptional<FRL5MeshStreamingState> ToMeshStreamingState(const FStreamableRenderResourceState& State);

// The LOD a residency that reads ahead reports for MeshLOD: State's requested first LOD where it is finer than its resident
// first LOD and than MeshLOD, so the rig of a LOD the engine streams in is made ahead of the update that finds it; else
// MeshLOD. Never coarser than MeshLOD, and finer only as far as the request; a request withdrawn reports MeshLOD again, and the LOD it
// reported goes out of use as any LOD a node stops reporting, the eviction delay behind its last report.
RL5MODULE_API FRL5MeshLOD LODToReportOf(FRL5MeshLOD MeshLOD, TOptional<FRL5MeshStreamingState> State);

// The mesh LODs in use and the components that asked for the rig. A LOD reported without a bound node is in use from its report
// to the eviction delay behind the frame end that stamps it; a bound node's from its last update to the delay behind it, as
// the last Sample found. Game thread.
class FRL5KeptAlive
{
public:
	// MeshLOD in use this frame, a negative one as 0, none where unset; Component (optional) joins the askers either way.
	// BoundNode (optional, a node's, listed by AddBoundNode): MeshLOD, set or not, becomes its LOD, and the LOD it held before
	// stays in use as an entry stamped at its last update. Whether a LOD is reported for the first time since the last frame
	// end; a bound node's set LOD always is: a node reports at its binds alone, and none behind its bound node's MarkOutOfUse until
	// its next update.
	bool ReportLOD(TOptional<FRL5MeshLOD> MeshLOD, USkeletalMeshComponent* Component, FRL5BoundNode* BoundNode = nullptr);
	// Listed from here on: every MarkRebindDue reaches it, and its LOD counts at each Sample while in use.
	void AddBoundNode(const TSharedRef<FRL5BoundNode>& BoundNode);
	// Listed no more, its node bound under another residency or none: the LOD it reported stays in use as an entry stamped at
	// its last update, as a LOD it reports no more does.
	void RemoveBoundNode(FRL5BoundNode& BoundNode);
	// Drops the entries stamped longer than EvictionDelay before NowSeconds (at 0 or less, every stamped one but at
	// NowSeconds), and each bound node held here alone whose LOD is out of use; keeps the finest left. A bound node its node holds
	// whose LOD went out of use is marked out of use (FRL5BoundNode::MarkOutOfUse).
	void Sample(double NowSeconds, double EvictionDelay);
	// FRL5BoundNode::MarkRebindDue of every bound node listed.
	void MarkRebindDue();
	// The last Sample's finest mesh LOD in use; unset where none is.
	TOptional<FRL5MeshLOD> GetFinest() const;
	// The earliest time the last Sample's LODs in use can go out of use at; the largest double where none is in use.
	double GetNextSampleSeconds() const;
	// Whether the last Sample found a bound node's LOD in use.
	bool HasBoundNodeInUse() const;
	// No entry, reported or stamped, and no bound node listed with a LOD reported: one reported since the last Sample counts.
	bool IsEmpty() const;
	// Stamps the LODs reported since the last frame end. Only the frame end takes the frame's report: an Advance also runs
	// mid-frame, from the compiling manager's Finish.
	void OnEndFrame(double NowSeconds);
	// The engine's join of each live asker's evaluation, over a copy, its post-evaluation run: whether one had a task.
	// It stands behind its callers' state and frame-end checks, as a join first would wait for every component at every
	// frame end; where it answers true the caller returns, having used nothing it read before the join. OnJoined is handed
	// the number of live askers joined.
	bool JoinEvaluations(TFunctionRef<void(uint32 NumJoined)> OnJoined);
	// Whether a bound node listed is a living node's. A node's end ends its claim on the rig, its component living on or not.
	bool HasLiveNode() const;
	// Drops the collected askers.
	void PruneComponents();
	void EmptyComponents();

private:
	friend struct FRL5SharedRigsTestSeam;

	// The engine's join of Component's evaluation: waits for its task and completes it, its post-evaluation run; false at
	// once where none stands.
	static bool JoinEvaluation(USkeletalMeshComponent& Component);

	struct FEntry
	{
		FRL5MeshLOD MeshLOD;
		double Seconds = 0.0;
		// Cleared by OnEndFrame alone.
		bool bSinceLastFrameEnd = true;
	};

	TArray<FEntry, TInlineAllocator<4>> Entries;
	TArray<TSharedRef<FRL5BoundNode>> BoundNodes;
	TSet<TWeakObjectPtr<USkeletalMeshComponent>> Components;
	TOptional<FRL5MeshLOD> Finest;
	double NextSampleSeconds = TNumericLimits<double>::Max();
	bool bBoundNodeInUse = false;
};
