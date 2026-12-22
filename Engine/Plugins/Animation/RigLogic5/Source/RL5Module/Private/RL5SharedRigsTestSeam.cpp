// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "RL5SharedRigsTestSeam.h"

#if WITH_DEV_AUTOMATION_TESTS

#include "DNA3Asset.h"
#include "DNA3Image.h"
#include "Engine/Engine.h"
#include "Engine/EngineBaseTypes.h"
#include "HAL/PlatformProcess.h"
#include "HAL/PlatformTime.h"
#include "Misc/App.h"
#include "RL5RigInstance.h"
#include "RL5RigLogic.h"

uint32 FRL5SharedRigsTestSeam::GetNumPlanCallsOnTheGameThread(const FRL5RigLogic& Rig)
{
	return Rig.TestRecord.NumPlanCallsOnTheGameThread;
}

uint32 FRL5SharedRigsTestSeam::GetNumMappingsCreatedOnTheGameThread(const FRL5RigLogic& Rig)
{
	return Rig.TestRecord.NumMappingsCreatedOnTheGameThread;
}

TSharedRef<const FRL5ReleaseCounts> FRL5SharedRigsTestSeam::GetTestRecord(const FRL5SharedRig& Rig)
{
	return Rig.TestRecord;
}

const FRL5Residency::FStepRecord& FRL5SharedRigsTestSeam::GetStepRecord(const FRL5Residency& Residency)
{
	return Residency.TestRecord;
}

FRL5RigResult FRL5SharedRigsTestSeam::TakeRig(URL5SharedRigs& Rigs, UDNA3Asset& Asset)
{
	const TSharedPtr<FRL5Residency> Residency = Rigs.GetResidency(Asset);
	if (!Residency.IsValid())
	{
		return FRL5RigResult();
	}
	Residency->KeepAlive(FRL5MeshLOD{0});
	const double NowSeconds = FApp::GetCurrentTime();
	const double WallSeconds = FPlatformTime::Seconds();
	if (Residency->GetImage()->IsStreamed())
	{
		do
		{
			Residency->WaitForTask();
		}
		while (Residency->Advance(NowSeconds, WallSeconds));
	}
	else
	{
		// A take that makes the residency fall back to Source leaves no task: the launch behind it asks the rig under Source.
		do
		{
			Residency->WaitForTask();
			Residency->TakeCompletedTask(WallSeconds, nullptr, nullptr);
			Residency->LaunchWholeImagesTask(nullptr);
		}
		while (Residency->HasTaskInFlight());
	}
	return Residency->TakeRig();
}

TSharedPtr<FRL5Residency> FRL5SharedRigsTestSeam::GetResidencyWithoutAnEditor(URL5SharedRigs& Rigs, UDNA3Asset& Asset)
{
	return Rigs.GetResidency(Asset, nullptr);
}

void FRL5SharedRigsTestSeam::Advance(URL5SharedRigs& Rigs, double NowSeconds)
{
	++Rigs.FrameEndNumber;
	Rigs.DrainBoundNodes();
	Rigs.BindDrained();
	Rigs.AdvanceResidencies(NowSeconds, NowSeconds, nullptr, TOptional<double>());
}

const FRL5RigInstance* FRL5SharedRigsTestSeam::GetRigInstance(const FAnimNode_RL5& Node)
{
	// The instance the next evaluation starts from: none behind a bind it has not applied whose outcome drops it.
	const FAnimNode_RL5::FBinding* Bound = Node.Binding.Get();
	if (Bound == nullptr || (Bound->BoundNode->Generation.load(std::memory_order_relaxed) != Bound->AppliedGeneration && !Bound->BoundNode->ForNode.Outcome.IsSameOutcome(Bound->Outcome)))
	{
		return nullptr;
	}
	return Bound->Instance.Get();
}

bool FRL5SharedRigsTestSeam::HasBinding(const FAnimNode_RL5& Node)
{
	return Node.Binding.IsValid();
}

bool FRL5SharedRigsTestSeam::SetStreamingState(FAnimNode_RL5& Node, TOptional<FRL5MeshStreamingState> State) const
{
	const TSharedPtr<FRL5Residency> Residency = Node.Binding.IsValid() ? Node.Binding->BoundNode->Residency.Pin() : nullptr;
	if (!Residency.IsValid())
	{
		return false;
	}
	Residency->TestStreamingState = State;
	return true;
}

uint32 FRL5SharedRigsTestSeam::GetNumRebindsAsked(const FRL5Residency& Residency)
{
	return Residency.TestRecord.NumRebindsAsked;
}

bool FRL5SharedRigsTestSeam::IsRebindDue(const FAnimNode_RL5& Node)
{
	return Node.Binding.IsValid() && Node.Binding->BoundNode->bRebindDue.load(std::memory_order_relaxed);
}

const FRL5SharedRig* FRL5SharedRigsTestSeam::GetBoundNodeRig(const FAnimNode_RL5& Node)
{
	return Node.Binding.IsValid() ? Node.Binding->BoundNode->ForNode.Outcome.Rig.Get() : nullptr;
}

TOptional<double> FRL5SharedRigsTestSeam::GetLastUpdatedSeconds(const FAnimNode_RL5& Node)
{
	return Node.Binding.IsValid() ? TOptional<double>(Node.Binding->BoundNode->LastUpdatedSeconds.load(std::memory_order_relaxed)) : TOptional<double>();
}

FAnimNode_RL5::FBinding::FEvaluationRecord FRL5SharedRigsTestSeam::GetEvaluationRecord(const FAnimNode_RL5& Node)
{
	if (!Node.Binding.IsValid())
	{
		return FAnimNode_RL5::FBinding::FEvaluationRecord();
	}
	FAnimNode_RL5::FBinding::FEvaluationRecord Record = Node.Binding->TestRecord;
	Record.NumBinds = Node.Binding->BoundNode->NumBinds;
	Record.NumLatchLooks = Node.Binding->BoundNode->NumLatchLooks;
	return Record;
}

void FRL5SharedRigsTestSeam::BindAtFrameEnd()
{
	DrainBoundNodes();
	BindDrained();
}

void FRL5SharedRigsTestSeam::DrainBoundNodes()
{
	if (URL5SharedRigs* Rigs = GEngine != nullptr ? GEngine->GetEngineSubsystem<URL5SharedRigs>() : nullptr)
	{
		Rigs->DrainBoundNodes();
	}
}

void FRL5SharedRigsTestSeam::BindDrained()
{
	if (URL5SharedRigs* Rigs = GEngine != nullptr ? GEngine->GetEngineSubsystem<URL5SharedRigs>() : nullptr)
	{
		++Rigs->FrameEndNumber;
		Rigs->BindDrained();
	}
}

uint32 FRL5SharedRigsTestSeam::GetNumFrameEndBinds(const URL5SharedRigs& Rigs)
{
	return Rigs.TestRecord.NumFrameEndBinds;
}
bool FRL5SharedRigsTestSeam::RewriteTheBoundJoints(FAnimNode_RL5& Node, TFunctionRef<void(TArray<FRL5JointMapping>& Joints)> Rewrite)
{
	if (!Node.Binding.IsValid() || !Node.Binding->Outcome.Holder.Mapping.IsValid() || !Node.Binding->Outcome.Holder.Mapping->LODs.IsValidIndex(static_cast<int32>(Node.Binding->RigLOD.Value)))
	{
		return false;
	}
	FAnimNode_RL5::FBinding& Bound = *Node.Binding;
	const TSharedRef<FRL5MeshMapping> Rewritten = MakeShareable(new FRL5MeshMapping(*Bound.Outcome.Holder.Mapping));
	Rewrite(Rewritten->LODs[static_cast<int32>(Bound.RigLOD.Value)].Joints);
	Bound.Outcome.Holder.Mapping = Rewritten;
	Bound.bPoseStale = true;
	return true;
}

const FRL5MeshMappingSummary& FRL5SharedRigsTestSeam::GetSummary(const FRL5MeshMapping& Mapping)
{
	return Mapping.Summary;
}

const FRL5MeshMapping::FIndexedCurve& FRL5SharedRigsTestSeam::GetControlCurves(const FRL5MeshMapping& Mapping)
{
	return Mapping.ControlCurves;
}

const FRL5MeshMapping::FIndexedCurve& FRL5SharedRigsTestSeam::GetMaskCurves(const FRL5MeshMapping& Mapping)
{
	return Mapping.MaskCurves;
}

void FRL5SharedRigsTestSeam::LetGo(const FRL5SharedRig& Rig, TSharedPtr<const FRL5MeshCapture>&& Mesh, TSharedPtr<const FRL5MeshMapping>&& Mapping)
{
	FRL5Residency::ReleaseOnAWorker(Rig, MoveTemp(Mesh), MoveTemp(Mapping));
}

bool FRL5SharedRigsTestSeam::EndFrame(FRL5Residency& Residency, double NowSeconds, const FRL5FrameEnd* FrameEnd, TOptional<UE::Tasks::FTaskEvent>* Gate)
{
	const bool bMoved = Residency.Advance(NowSeconds, NowSeconds, FrameEnd, Gate);
	Residency.OnEndFrame(NowSeconds);
	return bMoved;
}

void FRL5SharedRigsTestSeam::OnEndFrame(FRL5Residency& Residency, double NowSeconds)
{
	Residency.OnEndFrame(NowSeconds);
}

int32 FRL5SharedRigsTestSeam::GetFinestLODAlive(const FRL5Residency& Residency)
{
	const TOptional<FRL5MeshLOD> Finest = Residency.GetFinestMeshLODInUse();
	return Finest.IsSet() ? Finest->Value : INDEX_NONE;
}

bool FRL5SharedRigsTestSeam::IsLODReportedOrInUse(const FRL5Residency& Residency)
{
	return !Residency.KeptAlive.IsEmpty();
}

int32 FRL5SharedRigsTestSeam::GetNumComponents(const FRL5Residency& Residency)
{
	return Residency.KeptAlive.Components.Num();
}

int32 FRL5SharedRigsTestSeam::GetNumBoundNodes(const FRL5Residency& Residency)
{
	return Residency.KeptAlive.BoundNodes.Num();
}

TArray<TWeakPtr<const FRL5MeshCapture>> FRL5SharedRigsTestSeam::GetClaimedCaptures(const FRL5Residency& Residency)
{
	TArray<TWeakPtr<const FRL5MeshCapture>> Captures;
	for (const FRL5Residency::FClaimedMesh& Each : Residency.ClaimedMeshes)
	{
		Captures.Emplace(Each.Capture);
	}
	return Captures;
}

bool FRL5SharedRigsTestSeam::IsRigTaken(const FRL5Residency& Residency)
{
	return Residency.bRigTaken;
}

EDNA3ResidencyPolicy FRL5SharedRigsTestSeam::GetPolicy(const FRL5Residency& Residency)
{
	return Residency.Policy;
}

EDNA3EvictionPolicy FRL5SharedRigsTestSeam::GetEviction(const FRL5Residency& Residency)
{
	return Residency.Eviction;
}

EDNA3ReadAheadPolicy FRL5SharedRigsTestSeam::GetReadAhead(const FRL5Residency& Residency)
{
	return Residency.ReadAhead;
}

rl5::UnitRepresentation FRL5SharedRigsTestSeam::GetRepresentation(const FRL5Residency& Residency)
{
	return Residency.Representation;
}

void FRL5SharedRigsTestSeam::ReleaseCompletedTask(FRL5Residency& Residency, const FRL5FrameEnd* FrameEnd)
{
	Residency.ReleaseCompletedTask(FrameEnd);
}

int32 FRL5SharedRigsTestSeam::GetNumLiveHolders(const FRL5SharedRig& Rig)
{
	return Rig.Holders.Num();
}

TOptional<FRL5FrameEnd> FRL5SharedRigsTestSeam::MakeFrameEnd(const URL5SharedRigs& Rigs)
{
	return Rigs.MakeFrameEnd();
}

void FRL5SharedRigsTestSeam::AdvanceFrameEnd(URL5SharedRigs& Rigs, double NowSeconds)
{
	Rigs.AdvanceFrameEnd(NowSeconds, NowSeconds);
}

void FRL5SharedRigsTestSeam::OnEndFrame(URL5SharedRigs& Rigs)
{
	Rigs.OnEndFrame();
}

void FRL5SharedRigsTestSeam::OnWorldTickStart(URL5SharedRigs& Rigs)
{
	Rigs.OnWorldTickStart(nullptr, LEVELTICK_All, 0.0f);
}

void FRL5SharedRigsTestSeam::OnWorldTickEnd(URL5SharedRigs& Rigs)
{
	Rigs.OnWorldTickEnd(nullptr, LEVELTICK_All, 0.0f);
}

FRL5RigLogic* FRL5SharedRigsTestSeam::GetRigLogic(FRL5Residency& Residency, const FRL5FrameEnd& FrameEnd)
{
	return Residency.GetRigLogic(FrameEnd);
}

bool FRL5SharedRigsTestSeam::LaunchMapPass(FRL5Residency& Residency, uint32 FirstLOD)
{
	if (!Residency.Rig.IsValid())
	{
		return false;
	}
	return Residency.LaunchMapPass(Residency.Image->TryLockToFetch(), FRL5RigLOD{FirstLOD}, Residency.ListLiveHolders(ERL5HolderFilter::Live), nullptr);
}

const FRL5RigNames* FRL5SharedRigsTestSeam::GetNames(const FRL5SharedRig& Rig)
{
	return Rig.GetNames();
}

FRL5RigLogic& FRL5SharedRigsTestSeam::GetRigLogicOf(FRL5Residency& Residency, const FRL5FrameEnd& FrameEnd)
{
	return Residency.Rig->GetRigLogic(FrameEnd);
}

uint32 FRL5SharedRigsTestSeam::GetNumResidencyLookups(const URL5SharedRigs& Rigs)
{
	return Rigs.TestRecord.NumResidencyLookups;
}

uint32 FRL5SharedRigsTestSeam::GetNumGatesTriggered(const URL5SharedRigs& Rigs)
{
	return Rigs.TestRecord.NumGatesTriggered;
}

uint32 FRL5SharedRigsTestSeam::GetNumWalks(const URL5SharedRigs& Rigs)
{
	return Rigs.TestRecord.NumWalks;
}

uint32 FRL5SharedRigsTestSeam::GetNumVisits(const URL5SharedRigs& Rigs)
{
	return Rigs.TestRecord.NumVisits;
}

uint32 FRL5SharedRigsTestSeam::GetNumBoundNodesDrained(const URL5SharedRigs& Rigs)
{
	return Rigs.TestRecord.NumBoundNodesDrained;
}

bool FRL5SharedRigsTestSeam::MarkRebindDue(const FAnimNode_RL5& Node)
{
	if (!Node.Binding.IsValid())
	{
		return false;
	}
	Node.Binding->BoundNode->MarkRebindDue();
	return true;
}

uint32 FRL5SharedRigsTestSeam::GetNumTaskWaitsOnTheGameThread(const FRL5Residency& Residency)
{
	return Residency.Task.TestRecord.NumTaskWaitsOnTheGameThread;
}

bool FRL5SharedRigsTestSeam::IsQuiet(const FRL5Residency& Residency, double WallSeconds)
{
	return Residency.IsQuiet(WallSeconds);
}

double FRL5SharedRigsTestSeam::GetNextRetrySeconds(const FRL5Residency& Residency)
{
	return Residency.GetNextRetrySeconds();
}

void FRL5SharedRigsTestSeam::IssueOnAWorker(FRL5Residency& Residency)
{
	Residency.Task.Issue = FRL5ResidencyTask::EIssue::OnAWorker;
}

void FRL5SharedRigsTestSeam::HoldTheNextLaunch(FRL5Residency& Residency, const UE::Tasks::FTaskEvent& Held)
{
	Residency.Task.TestRecord.LaunchHeld.Emplace(Held);
}

void FRL5SharedRigsTestSeam::WaitForTheIssue(const FRL5Residency& Residency)
{
	const double Deadline = FPlatformTime::Seconds() + 30.0;
	while (Residency.Task.TestRecord.LastIssue.IsValid() && !Residency.Task.TestRecord.LastIssue.IsCompleted() && FPlatformTime::Seconds() < Deadline)
	{
		FPlatformProcess::Sleep(0.001f);
	}
}

const FDNA3LockedImage& FRL5SharedRigsTestSeam::GetLockedOfTheEndedTask(FRL5Residency& Residency)
{
	check(Residency.IsTaskComplete());
	return Residency.Task.GetResult().Locked;
}

const FRL5ResidencyUpdate* FRL5SharedRigsTestSeam::GetArrivalOfTheEndedTask(FRL5Residency& Residency)
{
	check(Residency.IsTaskComplete());
	return Residency.Task.GetResult().Arrival.GetPtrOrNull();
}

#if WITH_EDITOR
void FRL5SharedRigsTestSeam::LetGoOfCompilingManager(URL5SharedRigs& Rigs)
{
	Rigs.LetGoOfCompilingManager();
}

void FRL5SharedRigsTestSeam::TakeCompilingManager(URL5SharedRigs& Rigs)
{
	Rigs.TakeCompilingManager();
}
#endif

#endif
