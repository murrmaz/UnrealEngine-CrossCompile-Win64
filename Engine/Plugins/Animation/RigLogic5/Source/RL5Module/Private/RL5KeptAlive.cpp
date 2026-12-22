// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "RL5KeptAlive.h"

#include "Components/SkeletalMeshComponent.h"
#include "ProfilingDebugging/CpuProfilerTrace.h"
#include "RL5Module.h"
#include "RL5SharedRig.h"
#include "Stats/Stats.h"

DECLARE_CYCLE_STAT(TEXT("Residency Join Evaluations Time"), STAT_RigLogic5_ResidencyJoinEvaluationsTime, STATGROUP_RigLogic5);
DECLARE_DWORD_COUNTER_STAT(TEXT("Residency Num Components Joined"), STAT_RigLogic5_ResidencyNumComponentsJoined, STATGROUP_RigLogic5);

FRL5RigLOD ToRigLOD(FRL5MeshLOD MeshLOD, const FDNA3LODLimit& LODLimit)
{
	return FRL5RigLOD{LODLimit.EvaluatedLODOf(static_cast<uint32>(FMath::Max(MeshLOD.Value, 0)))};
}

TOptional<FRL5MeshStreamingState> ToMeshStreamingState(const FStreamableRenderResourceState& State)
{
	if (!State.IsValid())
	{
		return TOptional<FRL5MeshStreamingState>();
	}
	return FRL5MeshStreamingState{FRL5MeshLOD{State.LODCountToAssetFirstLODIdx(State.NumRequestedLODs)}, FRL5MeshLOD{State.LODCountToAssetFirstLODIdx(State.NumResidentLODs)}};
}

FRL5MeshLOD LODToReportOf(FRL5MeshLOD MeshLOD, TOptional<FRL5MeshStreamingState> State)
{
	if (!State.IsSet() || State->RequestedFirstLOD.Value >= State->ResidentFirstLOD.Value)
	{
		return MeshLOD;
	}
	return FRL5MeshLOD{FMath::Min(MeshLOD.Value, State->RequestedFirstLOD.Value)};
}

bool FRL5KeptAlive::ReportLOD(TOptional<FRL5MeshLOD> MeshLOD, USkeletalMeshComponent* Component, FRL5BoundNode* BoundNode)
{
	check(IsInGameThread());
	if (Component != nullptr)
	{
		Components.Add(Component);
	}
	const TOptional<FRL5MeshLOD> Reported = MeshLOD.IsSet() ? TOptional<FRL5MeshLOD>(FRL5MeshLOD{FMath::Max(MeshLOD->Value, 0)}) : TOptional<FRL5MeshLOD>();
	if (BoundNode != nullptr)
	{
		// The LOD it reports no more stays in use the eviction delay behind the node's last update in it, an entry stamped
		// then: ahead of the bind's own stamp.
		if (BoundNode->ReportedLOD.IsSet() && (!Reported.IsSet() || BoundNode->ReportedLOD->Value != Reported->Value))
		{
			const FRL5MeshLOD Left = BoundNode->ReportedLOD.GetValue();
			const double LeftSeconds = BoundNode->LastUpdatedSeconds.load(std::memory_order_relaxed);
			FEntry* Found = Entries.FindByPredicate([Left](const FEntry& Each) { return Each.MeshLOD.Value == Left.Value; });
			if (Found == nullptr)
			{
				Entries.Add(FEntry{Left, LeftSeconds, false});
			}
			else if (!Found->bSinceLastFrameEnd)
			{
				Found->Seconds = FMath::Max(Found->Seconds, LeftSeconds);
			}
		}
		BoundNode->ReportedLOD = Reported;
		return Reported.IsSet();
	}
	if (!Reported.IsSet())
	{
		return false;
	}
	const FRL5MeshLOD Each{Reported->Value};
	FEntry* Found = Entries.FindByPredicate([Each](const FEntry& Entry) { return Entry.MeshLOD.Value == Each.Value; });
	if (Found != nullptr && Found->bSinceLastFrameEnd)
	{
		return false;
	}
	if (Found != nullptr)
	{
		Found->bSinceLastFrameEnd = true;
	}
	else
	{
		Entries.Add(FEntry{Each, 0.0, true});
	}
	return true;
}

void FRL5KeptAlive::Sample(double NowSeconds, double EvictionDelay)
{
	check(IsInGameThread());
	// Inclusive, so the Advances at the frame end's NowSeconds that stamped an entry find it in use.
	const double Delay = FMath::Max(EvictionDelay, 0.0);
	Finest.Reset();
	NextSampleSeconds = TNumericLimits<double>::Max();
	bBoundNodeInUse = false;
	const auto Keep = [this](FRL5MeshLOD MeshLOD, double OutOfUseSeconds)
	{
		if (!Finest.IsSet() || MeshLOD.Value < Finest->Value)
		{
			Finest = MeshLOD;
		}
		NextSampleSeconds = FMath::Min(NextSampleSeconds, OutOfUseSeconds);
	};
	for (int32 Index = Entries.Num(); Index-- > 0;)
	{
		const FEntry& Each = Entries[Index];
		if (!Each.bSinceLastFrameEnd && NowSeconds - Each.Seconds > Delay)
		{
			Entries.RemoveAtSwap(Index);
			continue;
		}
		// An entry reported since the last frame end is stamped at that frame end, at NowSeconds or later.
		Keep(Each.MeshLOD, (Each.bSinceLastFrameEnd ? NowSeconds : Each.Seconds) + Delay);
	}
	for (int32 Index = BoundNodes.Num(); Index-- > 0;)
	{
		FRL5BoundNode& Each = *BoundNodes[Index];
		const double UpdatedSeconds = Each.LastUpdatedSeconds.load(std::memory_order_relaxed);
		if (Each.ReportedLOD.IsSet() && NowSeconds - UpdatedSeconds <= Delay)
		{
			Keep(Each.ReportedLOD.GetValue(), UpdatedSeconds + Delay);
			bBoundNodeInUse = true;
		}
		else if (BoundNodes[Index].IsUnique())
		{
			BoundNodes.RemoveAtSwap(Index);
		}
		else if (Each.ReportedLOD.IsSet())
		{
			Each.MarkOutOfUse();
		}
	}
}

void FRL5KeptAlive::AddBoundNode(const TSharedRef<FRL5BoundNode>& BoundNode)
{
	check(IsInGameThread());
	BoundNodes.Add(BoundNode);
}

void FRL5KeptAlive::RemoveBoundNode(FRL5BoundNode& BoundNode)
{
	check(IsInGameThread());
	ReportLOD(TOptional<FRL5MeshLOD>(), nullptr, &BoundNode);
	BoundNodes.RemoveAllSwap([&BoundNode](const TSharedRef<FRL5BoundNode>& Each) { return &Each.Get() == &BoundNode; });
}

void FRL5KeptAlive::MarkRebindDue()
{
	check(IsInGameThread());
	for (const TSharedRef<FRL5BoundNode>& Each : BoundNodes)
	{
		Each->MarkRebindDue();
	}
}

TOptional<FRL5MeshLOD> FRL5KeptAlive::GetFinest() const
{
	return Finest;
}

double FRL5KeptAlive::GetNextSampleSeconds() const
{
	return NextSampleSeconds;
}

bool FRL5KeptAlive::HasBoundNodeInUse() const
{
	return bBoundNodeInUse;
}

bool FRL5KeptAlive::IsEmpty() const
{
	// A bound node in use at the last Sample has its LOD reported still, or the report that unset it left an entry.
	return Entries.IsEmpty() && !BoundNodes.ContainsByPredicate([](const TSharedRef<FRL5BoundNode>& Each) { return Each->ReportedLOD.IsSet(); });
}

void FRL5KeptAlive::OnEndFrame(double NowSeconds)
{
	check(IsInGameThread());
	for (FEntry& Each : Entries)
	{
		if (Each.bSinceLastFrameEnd)
		{
			Each.Seconds = NowSeconds;
			Each.bSinceLastFrameEnd = false;
		}
	}
}

bool FRL5KeptAlive::JoinEvaluations(TFunctionRef<void(uint32 NumJoined)> OnJoined)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FRL5KeptAlive::JoinEvaluations);
	SCOPE_CYCLE_COUNTER(STAT_RigLogic5_ResidencyJoinEvaluationsTime);
	check(IsInGameThread());
	// A copy: the post-evaluation of a join is game code, which may bind a component of this residency.
	TArray<TWeakObjectPtr<USkeletalMeshComponent>, TInlineAllocator<16>> Joined;
	Joined.Reserve(Components.Num());
	for (const TWeakObjectPtr<USkeletalMeshComponent>& Each : Components)
	{
		Joined.Add(Each);
	}
	bool bHadTask = false;
	uint32 NumJoined = 0;
	for (const TWeakObjectPtr<USkeletalMeshComponent>& Each : Joined)
	{
		if (USkeletalMeshComponent* Component = Each.Get())
		{
			++NumJoined;
			bHadTask = JoinEvaluation(*Component) || bHadTask;
		}
	}
	INC_DWORD_STAT_BY(STAT_RigLogic5_ResidencyNumComponentsJoined, NumJoined);
	OnJoined(NumJoined);
	return bHadTask;
}

bool FRL5KeptAlive::JoinEvaluation(USkeletalMeshComponent& Component)
{
	return Component.HandleExistingParallelEvaluationTask(true, true);
}

bool FRL5KeptAlive::HasLiveNode() const
{
	// Relaxed: the flag alone is read, nothing the destruction publishes behind it; an answer read stale keeps the rig to the next visit.
	return BoundNodes.ContainsByPredicate([](const TSharedRef<FRL5BoundNode>& Each) { return !Each->bNodeDestroyed.load(std::memory_order_relaxed); });
}

void FRL5KeptAlive::PruneComponents()
{
	for (auto It = Components.CreateIterator(); It; ++It)
	{
		if (!It->IsValid())
		{
			It.RemoveCurrent();
		}
	}
}

void FRL5KeptAlive::EmptyComponents()
{
	Components.Empty();
}
