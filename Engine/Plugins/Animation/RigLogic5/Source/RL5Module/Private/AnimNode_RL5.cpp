// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "AnimNode_RL5.h"

#include "Algo/StableSort.h"
#include "AnimNode_RL5Binding.h"
#include "Animation/AnimCurveElementFlags.h"
#include "Animation/AnimInstance.h"
#include "Animation/AnimInstanceProxy.h"
#include "Animation/AnimTrace.h"
#include "Async/UniqueLock.h"
#include "BoneContainer.h"
#include "Components/LODSyncComponent.h"
#include "Components/PrimitiveComponent.h"
#include "Components/SkeletalMeshComponent.h"
#include "Containers/ArrayView.h"
#include "DNA3Asset.h"
#include "DNA3AssetUserData.h"
#include "DNA3Module.h"
#include "Engine/Engine.h"
#include "Engine/SkeletalMesh.h"
#include "Engine/SkinnedAsset.h"
#include "Engine/StreamableRenderAsset.h"
#include "GameFramework/Actor.h"
#include "HAL/IConsoleManager.h"
#include "HAL/LowLevelMemTracker.h"
#include "HAL/PlatformTime.h"
#include "LODSyncInterface.h"
#include "Logging/MessageLog.h"
#include "Logging/TokenizedMessage.h"
#include "Misc/App.h"
#include "Misc/AppTime.h"
#include "Misc/AssertionMacros.h"
#include "Misc/UObjectToken.h"
#include "PrimitiveSceneInfoData.h"
#include "ProfilingDebugging/CpuProfilerTrace.h"
#include "RL5MeshMapping.h"
#include "RL5Module.h"
#include "RL5Residency.h"
#include "RL5Result.h"
#include "RL5RigInstance.h"
#include "RL5RigLogic.h"
#include "RL5SharedRig.h"
#include "Rendering/SkeletalMeshRenderData.h"
#include "Stats/Stats.h"
#include "UObject/UObjectBaseUtility.h"

#include <riglogic5/riglogic/RigInstance.h>

#include UE_INLINE_GENERATED_CPP_BY_NAME(AnimNode_RL5)

// A node's binding, from its first bind on:
// - A bind (game thread: the anim instance's initialization, and the frame end for a bound node due - a rebind asked, by a
//   residency, the node's CacheBones or its update, or the mesh LOD found real the first time) follows the mesh, its
//   attached asset, the asset's residency and its rig, and reports to the residency, with the component and the mesh, the
//   mesh LOD in use once a frame end finds it real, none before. Until a LOD is reported no first use is launched and the
//   node passes its source pose through, unless a rig stands. It changes no standing rig: other components' evaluations
//   may be in flight around it; its report takes an ended first use, which stands no rig in their way, and the bind binds
//   that rig behind it. The bind publishes its outcome into the bound node and steps its generation; the node copies it at
//   its next update or evaluation: an outcome other than the one that stands drops the instance; under the one that stands,
//   the holder's mapping is taken into the node's copy, the instance kept. The LOD stays in use while the node updates
//   within LODThreshold: each update stamps its bound node. Past LODThreshold the node keeps what it holds until the
//   eviction delay runs out behind its last update within it. The node does no work on the game thread but its
//   initialization.
// - The first evaluation behind a bind logs its outcome and makes the instance, where no reserve, retire or schedule of
//   the rig runs: the plugin makes those under an FRL5FrameEnd, behind the join of the component's evaluation. An
//   evaluation behind the rig's generation rebinds the instance; one that finds RigLOD retired goes to the first LOD the
//   rig holds resident.
// - The update past the threshold, its last update within it older than the eviction delay, releases the binding: its
//   own copy at once, the bound node's at the frame end its push reaches; the rig it lets go of is held by its residency
//   still, and the instance's end is covered by the join of the component, which stays in Components.
// Every member is written by the initialization or by the node's updating or evaluating thread, which the proxy never
// runs beside one another; of the bound node, the game thread publishes the outcome and the node's apply copies it, under
// its lock, and the game thread writes the rest beside a CacheBones, an update or an evaluation on another, which write
// its flag, its threshold, its stamp and its release alone.
namespace UE::RL5Module::Private
{
	// A mesh LOD past a node's threshold, in the words the debug line and the log share.
	static FString DescribePastThreshold(int32 MeshLOD, int32 Threshold)
	{
		return FString::Printf(TEXT("mesh LOD %d is past LODThreshold %d"), MeshLOD, Threshold);
	}

	// Of Of: the node's copy, or the bound node's for a readout of what the next evaluation evaluates.
	static FString DescribePassThrough(const FRL5BindOutcome& Of, FRL5MeshLOD MeshLOD, int32 Threshold)
	{
		switch (Of.PassThrough)
		{
		case ERL5PassThrough::NoMesh:
			return TEXT("the component has no skeletal mesh");
		case ERL5PassThrough::NoUserData:
			return TEXT("no DNA3 asset user data on the mesh");
		case ERL5PassThrough::NoAsset:
			return TEXT("the mesh's DNA3 asset user data names no asset");
		case ERL5PassThrough::NoSharedRigs:
			return TEXT("the engine has no shared rigs subsystem");
		case ERL5PassThrough::ImageRefused:
			return TEXT("the DNA3 asset's image did not pass its gates: the log's error line on the asset says why");
		case ERL5PassThrough::PastLODThreshold:
			if (Threshold != INDEX_NONE && MeshLOD.Value > Threshold)
			{
				return DescribePastThreshold(MeshLOD.Value, Threshold);
			}
			// The node's update within the threshold asks the rebind; one past it asks none.
			return FString::Printf(TEXT("holds nothing since mesh LOD %d; bound again at the frame end behind an update within the threshold"), Of.MeshLOD.Value);
		case ERL5PassThrough::ImagePending:
			return TEXT("the DNA3 asset's rig is being made");
		case ERL5PassThrough::MappingPending:
			return TEXT("the mesh's mapping is being made");
		case ERL5PassThrough::ImageNotFetched:
			return TEXT("the DNA3 asset's image did not arrive");
		case ERL5PassThrough::RigRefused:
			return TEXT("the rig was refused: ") + DescribeResult(Of.RigResult);
		case ERL5PassThrough::SkeletonRefused:
			return FString::Printf(TEXT("the skeleton is not in the rig's joint frame: in the reference pose more than half of the %d bones compared are turned %.3f degrees or more from their joints' neutral rotations, past the bound of %.2f"),
				Of.Holder.SkeletonFrame->NumComparedJoints, Of.Holder.SkeletonFrame->ReferenceAngle, FRL5SkeletonFrame::MaxReferenceAngle);
		case ERL5PassThrough::NoNames:
			return TEXT("no names map the mesh: the image holds none and the mesh no cooked names record that fits; the log's error line on the mesh says why");
		default:
			return TEXT("not bound yet");
		}
	}

	// What an update finds of its component's LOD.
	enum class EMeshLODFound : uint8
	{
		// No render decided it.
		Seed,
		// Forced by the owner's LOD Sync at auto, a driver or the component rendered within the engine's recently-rendered
		// window. The render thread writes a render time while the game thread ticks, so the render may have landed behind
		// this frame's LOD Sync tick, which then forced its placeholder; the frame's end waits for that render, so the LOD
		// Sync's next tick is the first sure to have forced the measured LOD.
		Measured,
		Real,
	};

	// The forced LOD as an update finds it: Real unless the owner's LOD Sync writes it at auto - its ForcedLOD unset, the
	// component listed other than Disabled, a Drive entry resolved as the LOD Sync resolves its drivers, by name among the
	// owner's primitives that sync their LOD, and no console variable forcing a LOD. That LOD is the drivers' desired LOD,
	// a placeholder - their predicted LOD or a stale measured one, not always 0 - while no driver was rendered within the
	// engine's recently-rendered window. A ForcedLOD past the LOD Sync's LOD count, which it keeps private, falls back to
	// auto there and is Real here: the side that never withholds a stated LOD. Read at every look until the LOD is real:
	// the engine signals no change of a sync's components.
	static EMeshLODFound FindForcedMeshLOD(const USkinnedMeshComponent& Component)
	{
		const AActor* Owner = Component.GetOwner();
		const ULODSyncComponent* LODSync = Owner != nullptr ? Owner->FindComponentByClass<ULODSyncComponent>() : nullptr;
		if (LODSync == nullptr || LODSync->ForcedLOD >= 0)
		{
			return EMeshLODFound::Real;
		}
		const FName Name = Component.GetFName();
		const bool bSynced = LODSync->ComponentsToSync.ContainsByPredicate([Name](const FComponentSync& Sync) { return Sync.Name == Name && Sync.SyncOption != ESyncOption::Disabled; });
		if (!bSynced)
		{
			return EMeshLODFound::Real;
		}
		// The drivers as the LOD Sync resolves them: by name among the owner's primitives that sync their LOD.
		bool bDriven = false;
		bool bDriverRendered = false;
		Owner->ForEachComponent<UPrimitiveComponent>(false, [LODSync, &bDriven, &bDriverRendered](const UPrimitiveComponent* Primitive)
		{
			const FName PrimitiveName = Primitive->GetFName();
			if (Cast<ILODSyncInterface>(Primitive) != nullptr && LODSync->ComponentsToSync.ContainsByPredicate([PrimitiveName](const FComponentSync& Sync) { return Sync.Name == PrimitiveName && Sync.SyncOption == ESyncOption::Drive; }))
			{
				bDriven = true;
				bDriverRendered = bDriverRendered || Primitive->WasRecentlyRendered();
			}
		});
		if (!bDriven)
		{
			return EMeshLODFound::Real;
		}
		// Last: each lookup takes the console manager's lock. The engine reads r.SkeletalMeshForceLOD outside shipping
		// alone, where it registers it.
		const TCHAR* const ForcingVariables[] = {
			TEXT("r.ForceLOD"),
#if !UE_BUILD_SHIPPING
			TEXT("r.SkeletalMeshForceLOD"),
#endif
		};
		for (const TCHAR* VariableName : ForcingVariables)
		{
			const IConsoleVariable* Variable = IConsoleManager::Get().FindConsoleVariable(VariableName, false);
			if (Variable != nullptr && Variable->GetInt() >= 0)
			{
				return EMeshLODFound::Real;
			}
		}
		return Component.bRecentlyRendered || bDriverRendered ? EMeshLODFound::Measured : EMeshLODFound::Seed;
	}

	// The engine's LOD of the component as a look finds it. Real at once where no render can make it another: none renders
	// it - no mesh object once the render state stands, or none can ever render - or its mesh's render data holds one LOD,
	// into which the engine clamps the predicted LOD; every always-visible skinned proxy the engine makes holds one, and
	// the renderer writes no render time for it. Else Real where it is forced, as FindForcedMeshLOD finds it, or a render
	// decided it; until a first render the measured LOD is a seed. A host that cannot render, a server among them,
	// evaluates at the component's LOD, its forced or minimum LOD where the game sets one: the LOD the pose's required
	// bones follow.
	static EMeshLODFound FindMeshLOD(const USkinnedMeshComponent& Component)
	{
		if (Component.GetMeshObject() == nullptr && (!FApp::CanEverRender() || Component.IsRenderStateCreated()))
		{
			return EMeshLODFound::Real;
		}
		// The mesh's render data, not the mesh object's: the same data, read without the mesh object. Drawn or not: a head
		// never drawn holds its one LOD's rig from its first look, so On Demand saves it nothing.
		const USkinnedAsset* Asset = Component.GetSkinnedAsset();
		const FSkeletalMeshRenderData* RenderData = Asset != nullptr ? Asset->GetResourceForRendering() : nullptr;
		if (RenderData != nullptr && RenderData->LODRenderData.Num() == 1)
		{
			return EMeshLODFound::Real;
		}
		if (Component.GetForcedLOD() > 0)
		{
			return FindForcedMeshLOD(Component);
		}
		return Component.bRecentlyRendered ? EMeshLODFound::Real : EMeshLODFound::Seed;
	}
}

// A node's own work: its source pose is evaluated before the first of them starts.
DECLARE_CYCLE_STAT(TEXT("Bind Time"), STAT_RigLogic5_BindTime, STATGROUP_RigLogic5);
DECLARE_CYCLE_STAT(TEXT("Evaluate Time"), STAT_RigLogic5_EvaluateTime, STATGROUP_RigLogic5);
DECLARE_CYCLE_STAT(TEXT("Read Inputs Time"), STAT_RigLogic5_ReadInputsTime, STATGROUP_RigLogic5);
DECLARE_CYCLE_STAT(TEXT("Evaluate Rig Time"), STAT_RigLogic5_EvaluateRigTime, STATGROUP_RigLogic5);
DECLARE_CYCLE_STAT(TEXT("Write Pose Time"), STAT_RigLogic5_WritePoseTime, STATGROUP_RigLogic5);
DECLARE_CYCLE_STAT(TEXT("Write Curves Time"), STAT_RigLogic5_WriteCurvesTime, STATGROUP_RigLogic5);
// Summed over the nodes of a frame.
DECLARE_DWORD_COUNTER_STAT(TEXT("Evaluated Node Count"), STAT_RigLogic5_EvaluatedNodeCount, STATGROUP_RigLogic5);
DECLARE_DWORD_COUNTER_STAT(TEXT("Pass-Through Node Count"), STAT_RigLogic5_PassThroughNodeCount, STATGROUP_RigLogic5);
// The pass-through nodes whose mesh's mapping is not published yet, and, a defect each, those whose instance the rig
// refused to rebind, set at a LOD or evaluate.
DECLARE_DWORD_COUNTER_STAT(TEXT("Stale Evaluate Count"), STAT_RigLogic5_StaleEvaluateCount, STATGROUP_RigLogic5);
// The evaluations that found their rig LOD retired under them: a node back within its threshold whose bind waited past
// it over the retire's publish.
DECLARE_DWORD_COUNTER_STAT(TEXT("Evicted LOD Evaluate Count"), STAT_RigLogic5_EvictedLODEvaluateCount, STATGROUP_RigLogic5);
DECLARE_DWORD_COUNTER_STAT(TEXT("Written Joint Count"), STAT_RigLogic5_WrittenJointCount, STATGROUP_RigLogic5);
DECLARE_DWORD_COUNTER_STAT(TEXT("Written Morph Target Curve Count"), STAT_RigLogic5_WrittenMorphTargetCurveCount, STATGROUP_RigLogic5);
DECLARE_DWORD_COUNTER_STAT(TEXT("Written Animated Map Curve Count"), STAT_RigLogic5_WrittenAnimatedMapCurveCount, STATGROUP_RigLogic5);

FAnimNode_RL5::FAnimNode_RL5() = default;

FAnimNode_RL5::~FAnimNode_RL5() = default;

FAnimNode_RL5::FAnimNode_RL5(const FAnimNode_RL5& Other)
	: FAnimNode_Base(Other)
	, Source(Other.Source)
	, LODThreshold(Other.LODThreshold)
{
}

FAnimNode_RL5& FAnimNode_RL5::operator=(const FAnimNode_RL5& Other)
{
	FAnimNode_Base::operator=(Other);
	Source = Other.Source;
	LODThreshold = Other.LODThreshold;
	return *this;
}

bool FAnimNode_RL5::IsBound() const
{
	return Binding.IsValid() && Binding->BoundNode->ForNode.Outcome.IsBound() && !Binding->BoundNode->FindPendingRelease().IsSet();
}

int32 FAnimNode_RL5::GetRigLOD() const
{
	return Binding.IsValid() && Binding->Outcome.IsBound() ? static_cast<int32>(Binding->RigLOD.Value) : INDEX_NONE;
}

void FAnimNode_RL5::Initialize_AnyThread(const FAnimationInitializeContext& Context)
{
	FAnimNode_Base::Initialize_AnyThread(Context);
	Source.Initialize(Context);
}

void FAnimNode_RL5::CacheBones_AnyThread(const FAnimationCacheBonesContext& Context)
{
	Source.CacheBones(Context);
	if (!Binding.IsValid())
	{
		return;
	}
	// Behind the source's CacheBones: the tag counts the node's own allocations alone.
	LLM_SCOPE_BYTAG(Animation_RigLogic5);
	// The engine's call behind every LOD change and recalculation of the required bones, a mesh swapped without an
	// initialization among them: the frame end behind binds, on the game thread.
	Binding->BoundNode->MarkRebindDue();
	// The copy alone is judged: the bound node's outcome is taken at the update or evaluation behind, which judges it alike.
	const FBoneContainer& RequiredBones = Context.AnimInstanceProxy->GetRequiredBones();
	if (!Binding->PassThroughOnAnotherBoneLayout(Binding->Outcome, RequiredBones) && Binding->Outcome.Holder.Mapping.IsValid())
	{
		Binding->CacheBoneIndices(RequiredBones, FRL5MeshLOD{Context.AnimInstanceProxy->GetLODLevel()});
	}
	// The instance's LOD is the evaluation's to set: it may be at another generation of the rig until rebound.
	Binding->bPoseStale = true;
}

void FAnimNode_RL5::Update_AnyThread(const FAnimationUpdateContext& Context)
{
	GetEvaluateGraphExposedInputs().Execute(Context);
	Source.Update(Context);
	if (Binding.IsValid())
	{
		Binding->ApplyBindOutcome(Context.AnimInstanceProxy->GetRequiredBones());
		// In use means updated, not evaluated: an update within the threshold keeps the LOD its node reported in use. The
		// approximate time, which any thread reads with no ensure: an eviction heartbeat judged against a delay of
		// seconds, no time a pose or the simulation follows.
		const double NowSeconds = FAppTime::GetApproximateCurrentTime();
		FRL5BoundNode& BoundNode = *Binding->BoundNode;
		// Taken on either side of the threshold, so a bind past it never reads a threshold an exposed input replaced.
		const bool bThresholdChanged = BoundNode.ForBind.Threshold.load(std::memory_order_relaxed) != LODThreshold;
		if (bThresholdChanged)
		{
			BoundNode.ForBind.Threshold.store(LODThreshold, std::memory_order_relaxed);
		}
		if (IsLODEnabled(Context.AnimInstanceProxy))
		{
			BoundNode.StampUpdate(NowSeconds);
			// Within the threshold: a threshold changed, or an outcome past it the node holds back within it ahead of the
			// CacheBones behind the change, asks the frame end's bind. Two compares a steady update.
			if (bThresholdChanged || Binding->Outcome.PassThrough == ERL5PassThrough::PastLODThreshold)
			{
				BoundNode.MarkRebindDue();
			}
		}
		else if (Binding->Outcome.Rig.IsValid() && BoundNode.HasOutlivedEvictionDelay(NowSeconds))
		{
			Binding->ReleaseBinding(Context.AnimInstanceProxy);
		}
	}
	// The node's own copy: the bound node's outcome is the game thread's to read.
	TRACE_ANIM_NODE_VALUE(Context, TEXT("Bound"), Binding.IsValid() && Binding->Outcome.IsBound());
	TRACE_ANIM_NODE_VALUE(Context, TEXT("Rig LOD"), Binding.IsValid() ? static_cast<int32>(Binding->RigLOD.Value) : 0);
}

void FAnimNode_RL5::OnInitializeAnimInstance(const FAnimInstanceProxy* InProxy, const UAnimInstance* InAnimInstance)
{
	LLM_SCOPE_BYTAG(Animation_RigLogic5);
	FAnimNode_Base::OnInitializeAnimInstance(InProxy, InAnimInstance);
	if (!Binding.IsValid())
	{
		Binding = MakeUnique<FBinding>();
	}
	FRL5BoundNode& BoundNode = *Binding->BoundNode;
	USkeletalMeshComponent* Component = InAnimInstance != nullptr ? InAnimInstance->GetSkelMeshComponent() : nullptr;
	checkf(Component == nullptr || !Component->IsRunningParallelEvaluation(), TEXT("RigLogic 5 node initialized beside an evaluation task of its component, which InitializeAnimation joins first: it writes the node's own members, which that task reads. An anim instance a caller evaluates on a thread of its own stands outside this check."));
	BoundNode.AnimInstance = InAnimInstance;
	BoundNode.ForBind.Threshold.store(GetLODThreshold(), std::memory_order_relaxed);
	BoundNode.ForNode.bMeshLODIsReal.store(false, std::memory_order_relaxed);
	BoundNode.MeasuredAtFrameEnd = 0;
	BoundNode.ForNode.bUsesRenderTimeOnScreen.store(Component != nullptr && Component->bUseScreenRenderStateForUpdate, std::memory_order_relaxed);
	Binding->SceneInfoData = Component != nullptr ? &Component->GetSceneData() : nullptr;
	Binding->LastSeenRenderTime.Reset();
	if (!BoundNode.FrameEndDue.IsValid())
	{
		if (const URL5SharedRigs* Rigs = GEngine != nullptr ? GEngine->GetEngineSubsystem<URL5SharedRigs>() : nullptr)
		{
			BoundNode.FrameEndDue = Rigs->GetFrameEndDue();
		}
	}
	BoundNode.PublishPendingRelease();
	// A mesh rebuilt in place re-initializes its components' anim instances: the one bind that reads its names and
	// reference rotations.
	BoundNode.Bind(ERL5NameCheck::Compare);
	// Applied here, the node idle: one initialized again on another mesh lets go of the rig it held now, not at an update
	// an inactive branch never runs.
	Binding->ApplyBindOutcome(InProxy->GetRequiredBones());
}

bool FRL5BoundNode::LatchMeshLOD(const USkeletalMeshComponent* Component, uint64 FrameEndNumber)
{
	// A frame end alone looks: it runs behind its component's tick, which decided the frame's LOD ahead of the animation.
	// The initialization runs outside a tick and reads the LOD of the tick before it, or the seed, whatever forced LOD the
	// tick behind it applies: its bind reports none.
	bool bReal = ForNode.bMeshLODIsReal.load(std::memory_order_relaxed);
	if (!bReal && Component != nullptr)
	{
#if WITH_DEV_AUTOMATION_TESTS
		++NumLatchLooks;
#endif
		ForNode.bUsesRenderTimeOnScreen.store(Component->bUseScreenRenderStateForUpdate, std::memory_order_relaxed);
		using UE::RL5Module::Private::EMeshLODFound;
		const EMeshLODFound Found = UE::RL5Module::Private::FindMeshLOD(*Component);
		bReal = Found == EMeshLODFound::Real || (Found == EMeshLODFound::Measured && MeasuredAtFrameEnd != 0 && MeasuredAtFrameEnd < FrameEndNumber);
		ForNode.bMeshLODIsReal.store(bReal, std::memory_order_relaxed);
		if (Found == EMeshLODFound::Measured && MeasuredAtFrameEnd == 0)
		{
			MeasuredAtFrameEnd = FrameEndNumber;
		}
	}
	return bReal;
}

bool FRL5BoundNode::BindAtFrameEnd(uint64 FrameEndNumber)
{
	check(IsInGameThread());
	if (bNodeDestroyed.load(std::memory_order_acquire))
	{
		DropOutcome();
		return false;
	}
	PublishPendingRelease();
	// A latched bound node pushed for no rebind - a rig its node let go of - reads no component.
	const bool bWasReal = ForNode.bMeshLODIsReal.load(std::memory_order_relaxed);
	if (bWasReal && !bRebindDue.load(std::memory_order_relaxed))
	{
		return false;
	}
	const UAnimInstance* Instance = AnimInstance.Get();
	const USkeletalMeshComponent* Component = Instance != nullptr ? Instance->GetSkelMeshComponent() : nullptr;
	// Read and cleared at once, behind the drain's exchange: a push landing ahead of it is bound here, one
	// landing behind it finds the bound node drained and queues it for the next frame end. A push the bind behind makes itself
	// - a residency's rebind its first bind on a mesh asks, its residency made - binds the bound node once more there.
	const bool bRebindAsked = bRebindDue.exchange(false, std::memory_order_acq_rel);
	const bool bFoundReal = !bWasReal && LatchMeshLOD(Component, FrameEndNumber);
	if (!bFoundReal && !bRebindAsked)
	{
		return false;
	}
	Bind(ERL5NameCheck::Skip);
	return true;
}

void FRL5BoundNode::PublishOutcome(FRL5BindOutcome Outcome, bool bStepsGeneration)
{
	check(IsInGameThread());
	{
		UE::TUniqueLock Lock(BindLock);
		Swap(ForNode.Outcome, Outcome);
		if (bStepsGeneration)
		{
			Generation.store(Generation.load(std::memory_order_relaxed) + 1u, std::memory_order_relaxed);
		}
	}
	// Outcome holds the one replaced: what a bind wrote and the node did not apply goes as the node's own copy goes, the
	// release ending it.
	Outcome.LetGo(ForNode.Outcome.Holder);
}

void FRL5BoundNode::PublishPendingRelease()
{
	if (const TOptional<FRL5MeshLOD> Pending = FindPendingRelease(); Pending.IsSet())
	{
		PublishOutcome(FRL5BindOutcome::MakeReleased(Pending.GetValue(), ForNode.Outcome.MeshName), false);
	}
}

void FRL5BoundNode::DropOutcome()
{
	check(IsInGameThread());
	PublishOutcome(FRL5BindOutcome(), false);
	if (const TSharedPtr<FRL5Residency> Left = Residency.Pin())
	{
		Left->RemoveBoundNode(*this);
	}
}

void FRL5BoundNode::Bind(ERL5NameCheck NameCheck)
{
	SCOPE_CYCLE_COUNTER(STAT_RigLogic5_BindTime);
	// One a bind: a steady frame has none.
	TRACE_CPUPROFILER_EVENT_SCOPE(RL5Bind);
	check(IsInGameThread());
#if WITH_DEV_AUTOMATION_TESTS
	++NumBinds;
#endif
	const UAnimInstance* Instance = AnimInstance.Get();
	USkeletalMeshComponent* Component = Instance != nullptr ? Instance->GetSkelMeshComponent() : nullptr;
	USkeletalMesh* Mesh = Component != nullptr ? Component->GetSkeletalMeshAsset() : nullptr;
	const int32 MeshLOD = Instance != nullptr ? Instance->GetLODLevel() : 0;
	const bool bCompare = NameCheck == ERL5NameCheck::Compare;
	EvictionDelaySeconds.store(FRL5Residency::GetEvictionDelaySeconds(), std::memory_order_relaxed);
	const double NowSeconds = FApp::GetCurrentTime();
	// Read once: the node's update may store another beside the bind.
	const int32 Threshold = ForBind.Threshold.load(std::memory_order_relaxed);
	// A bind that compares names does not wait: no later bind compares them. The rebind is asked again behind the node's
	// update back within the threshold, by its CacheBones, its threshold changed or the outcome past it it holds.
	if (!bCompare && Threshold != INDEX_NONE && MeshLOD > Threshold && ForNode.Outcome.Rig.IsValid() && !HasOutlivedEvictionDelay(NowSeconds))
	{
		return;
	}
	const TSharedPtr<FRL5Residency> BoundAtStart = Residency.Pin();
	// The LOD evaluated and the threshold's test stay the update's; a residency that reads ahead widens what it keeps for
	// a finer LOD the mesh's streaming asks.
	TOptional<FRL5MeshLOD> NewReportedLOD;
	if (ForNode.bMeshLODIsReal.load(std::memory_order_relaxed) && !IsOutOfUse())
	{
		NewReportedLOD.Emplace(FRL5MeshLOD{MeshLOD});
	}
	LLM_SCOPE_BYTAG(Animation_RigLogic5);
	const UDNA3AssetUserData* UserData = Mesh != nullptr ? Mesh->GetAssetUserData<UDNA3AssetUserData>() : nullptr;
	UDNA3Asset* Asset = UserData != nullptr ? UserData->DNA3Asset.Get() : nullptr;
	URL5SharedRigs* Rigs = GEngine != nullptr ? GEngine->GetEngineSubsystem<URL5SharedRigs>() : nullptr;
	rl5::Result NewRigResult;
	TSharedPtr<FRL5SharedRig> NewRig;
	FRL5PublishedMapping NewHolder;
	ERL5PassThrough NewPassThrough = ERL5PassThrough::None;
	TSharedPtr<FRL5Residency> Found;
	if (Mesh == nullptr)
	{
		NewPassThrough = ERL5PassThrough::NoMesh;
	}
	else if (UserData == nullptr)
	{
		NewPassThrough = ERL5PassThrough::NoUserData;
	}
	else if (Asset == nullptr)
	{
		NewPassThrough = ERL5PassThrough::NoAsset;
	}
	else if (Rigs == nullptr)
	{
		NewPassThrough = ERL5PassThrough::NoSharedRigs;
	}
	else if (Found = Rigs->GetResidency(*Asset); !Found.IsValid())
	{
		NewPassThrough = ERL5PassThrough::ImageRefused;
	}
	else if (Threshold != INDEX_NONE && MeshLOD > Threshold)
	{
		NewPassThrough = ERL5PassThrough::PastLODThreshold;
	}
	else
	{
		// Moved, never made anew: the node holds this bound node for its life, and the frame end writes no node.
		if (Found != BoundAtStart)
		{
			if (BoundAtStart.IsValid())
			{
				BoundAtStart->RemoveBoundNode(*this);
			}
			Found->ListBoundNode(AsShared());
		}
		// Reported first: it may take an ended first use, whose rig the TakeRig behind it hands out, or launch the task whose
		// rig a later take hands out.
		Found->KeepAlive(NewReportedLOD, Component, Mesh, this);
		// Of the binds the initialization's alone stamps: it stands for the first update, which the anim instance's next
		// UpdateAnimation runs where the node's branch of its graph is active; where none comes, the LOD the next bind reports
		// goes out of use once, at the eviction delay. Behind the report, which stamps the LOD it replaces at the last update.
		if (bCompare)
		{
			LastUpdatedSeconds.store(NowSeconds, std::memory_order_relaxed);
		}
		const FRL5RigResult Taken = Found->TakeRig();
		NewRig = Taken.Rig;
		NewRigResult = Taken.Result;
		if (!NewRig.IsValid())
		{
			if (Taken.Fetch == ERL5ImageFetch::Pending)
			{
				NewPassThrough = ERL5PassThrough::ImagePending;
			}
			else if (Taken.Fetch == ERL5ImageFetch::Failed)
			{
				NewPassThrough = ERL5PassThrough::ImageNotFetched;
			}
			else
			{
				// No rig asked for behind a fetch that brought every unit: the gate refused them.
				NewPassThrough = NewRigResult ? ERL5PassThrough::ImageRefused : ERL5PassThrough::RigRefused;
			}
		}
		else
		{
			NewHolder = NewRig->GetMapping(*Mesh, NameCheck);
			if (!NewHolder.Mapping.IsValid() && NewHolder.Mesh != ForNode.Outcome.Holder.Mesh)
			{
				Found->MarkRebindDue();
			}
			if (!NewHolder.Mapping.IsValid())
			{
				NewPassThrough = NewHolder.bNoNames ? ERL5PassThrough::NoNames : ERL5PassThrough::MappingPending;
			}
			else if (!NewHolder.IsSkeletonInRigFrame())
			{
				NewPassThrough = ERL5PassThrough::SkeletonRefused;
			}
		}
	}

	// None for no mesh: the engine evaluates no component without one, so no evaluation logs it.
	const FName MeshName = Mesh != nullptr ? Mesh->GetFName() : NAME_None;
	// Bound under no residency: listed in none, the LOD it reported left to the one it was listed in.
	if (!Found.IsValid() && BoundAtStart.IsValid())
	{
		BoundAtStart->RemoveBoundNode(*this);
	}
	// An asset that made no residency - no image, no configuration - waits for one, asked a rebind when it is made or the
	// asset's image is replaced; no mesh, user data, asset or shared rigs is found behind the node's next CacheBones or
	// initialization.
	if (Rigs != nullptr && Asset != nullptr && !Found.IsValid())
	{
		Rigs->WaitForResidency(*Asset, AsShared());
	}
	// The initialization's, the node idle: behind every rebind this bind asked itself. A frame end's bind took the flag in
	// BindAtFrameEnd's exchange.
	if (bCompare)
	{
		bRebindDue.store(false, std::memory_order_relaxed);
	}
	FRL5BindOutcome NewOutcome{NewRig, MoveTemp(NewHolder), NewPassThrough, NewRigResult, FRL5MeshLOD{MeshLOD}, MeshName};
	// A publish asks its residency's nodes for a rebind, so the bind behind it finds the outcome that stands and a new
	// mapping of the holder, which the node takes with the instance kept; a publish never takes one back.
	const FRL5BindOutcome& Outcome = ForNode.Outcome;
	const bool bSameOutcome = NewOutcome.IsSameOutcome(Outcome);
	if (bSameOutcome)
	{
		NewOutcome.MeshLOD = Outcome.MeshLOD;
	}
	// A rig a bind lets go of was taken under the residency bound at the bind's start, which a rig held with no LOD in use
	// leaves at rest: listed, so its frame end finds it let go of.
	const bool bRigLeft = Outcome.Rig.IsValid() && Outcome.Rig != NewOutcome.Rig;
	PublishOutcome(MoveTemp(NewOutcome), true);
	if (bRigLeft && BoundAtStart.IsValid())
	{
		BoundAtStart->MarkFrameEndDue();
	}
	if (bSameOutcome)
	{
		return;
	}
#if WITH_EDITOR
	// The person's channel: the editor's load errors, behind tokens of the mesh and the asset. The log's own line is
	// the evaluation's. A skeleton refused is the pair's entry, written with its verdict. A mesh carrying no DNA3 asset
	// is the author's to cure.
	const FRL5BindOutcome& Standing = Outcome;
	const ERL5PassThrough PassThrough = Standing.PassThrough;
	const bool bRigRefused = PassThrough == ERL5PassThrough::RigRefused;
	if (bRigRefused || PassThrough == ERL5PassThrough::NoUserData || PassThrough == ERL5PassThrough::NoAsset)
	{
		FMessageLog LoadErrors(TEXT("LoadErrors"));
		LoadErrors.SuppressLoggingToOutputLog(true);
		const TSharedRef<FTokenizedMessage> Entry = LoadErrors.Warning();
		if (bRigRefused)
		{
			Entry->AddToken(FUObjectToken::Create(Mesh))
				->AddToken(FTextToken::Create(FText::FromString(TEXT("RigLogic 5 node passing the source pose through: ") + UE::RL5Module::Private::DescribePassThrough(Standing, FRL5MeshLOD{MeshLOD}, Threshold))))
				->AddToken(FUObjectToken::Create(Asset));
		}
		else if (PassThrough == ERL5PassThrough::NoUserData)
		{
			Entry->AddToken(FTextToken::Create(FText::FromString(TEXT("A RigLogic 5 node drives the rig of the DNA3 asset its mesh carries, and the mesh"))))
				->AddToken(FUObjectToken::Create(Mesh))
				->AddToken(FTextToken::Create(FText::FromString(TEXT("has no DNA3 Data: on it the node passes the pose through. Add DNA3 Data to the mesh's Asset User Data and pick the DNA3 asset in it."))));
		}
		else
		{
			Entry->AddToken(FTextToken::Create(FText::FromString(TEXT("A RigLogic 5 node drives the rig of the DNA3 asset its mesh carries, and the DNA3 Data of the mesh"))))
				->AddToken(FUObjectToken::Create(Mesh))
				->AddToken(FTextToken::Create(FText::FromString(TEXT("names no DNA3 asset: on it the node passes the pose through. Pick the DNA3 asset in the mesh's DNA3 Data."))));
		}
	}
#endif
}

FAnimNode_RL5::FBinding::~FBinding()
{
	// The instance ends ahead of the copy's reference, which the push's frame end may find the last.
	Instance.Reset();
	const bool bRigLeft = Outcome.Rig.IsValid();
	Outcome.LetGo(FRL5PublishedMapping());
	Outcome = FRL5BindOutcome();
	BoundNode->bNodeDestroyed.store(true, std::memory_order_release);
	if (IsInGameThread())
	{
		BoundNode->DropOutcome();
		if (bRigLeft)
		{
			BoundNode->MarkFrameEndDue();
		}
	}
	else
	{
		BoundNode->MarkFrameEndDue();
	}
}

void FRL5BindOutcome::LetGo(const FRL5PublishedMapping& Keep)
{
	if (Rig.IsValid() && (Holder.Mesh != Keep.Mesh || Holder.Mapping != Keep.Mapping))
	{
		FRL5Residency::ReleaseOnAWorker(*Rig, Holder.Mesh != Keep.Mesh ? MoveTemp(Holder.Mesh) : nullptr, Holder.Mapping != Keep.Mapping ? MoveTemp(Holder.Mapping) : nullptr);
	}
}

void FAnimNode_RL5::FBinding::ReleaseBinding(const FAnimInstanceProxy* Proxy)
{
	const FRL5MeshLOD MeshLOD{Proxy->GetLODLevel()};
	// Ahead of the push the apply below makes: the frame end that drains it publishes the release into the bound node.
	BoundNode->ReleasedAt.store(FRL5BoundNode::FReleasedAt{AppliedGeneration, MeshLOD.Value}, std::memory_order_relaxed);
	ApplyOutcome(FRL5BindOutcome::MakeReleased(MeshLOD, Outcome.MeshName));
}

void FAnimNode_RL5::FBinding::ApplyBindOutcome(const FBoneContainer& RequiredBones)
{
	if (BoundNode->Generation.load(std::memory_order_relaxed) == AppliedGeneration)
	{
		return;
	}
	// Copied: the node evaluates through its own references, which hold the rig and the mapping under the evaluation
	// whatever a bind publishes behind it.
	FRL5BindOutcome Bound;
	{
		UE::TUniqueLock Lock(BoundNode->BindLock);
		Bound = BoundNode->ForNode.Outcome;
		AppliedGeneration = BoundNode->Generation.load(std::memory_order_relaxed);
	}
	ForTestRecord([](FEvaluationRecord& Record) { ++Record.NumApplies; });
	// Judged here, where every outcome is taken: one bound on the mesh ahead of a swap with no initialization would bring
	// back the mapping a CacheBones behind the swap let go of.
	if (PassThroughOnAnotherBoneLayout(Bound, RequiredBones))
	{
		// The copy's mapping goes as the node's own goes; its rig and capture are the node's.
		Bound.LetGo(Outcome.Holder);
		return;
	}
	if (!Bound.IsSameOutcome(Outcome))
	{
		ApplyOutcome(MoveTemp(Bound));
		return;
	}
	if (Outcome.Holder.Mapping == Bound.Holder.Mapping)
	{
		Outcome.Holder = MoveTemp(Bound.Holder);
		return;
	}
	const uint64 StartCycles = StartTestClock();
	Outcome.LetGo(Bound.Holder);
	Outcome.Holder = MoveTemp(Bound.Holder);
	EvictedBelowLOD = FRL5RigLOD();
	bPoseStale = true;
	ForTestRecord([StartCycles](FEvaluationRecord& Record)
	{
		++Record.NumSwaps;
		Record.SwapSeconds += FPlatformTime::ToSeconds64(FPlatformTime::Cycles64() - StartCycles);
	});
}

void FAnimNode_RL5::FBinding::ApplyOutcome(FRL5BindOutcome NewOutcome)
{
	// A node with a mapping is bound to a rig.
	Outcome.LetGo(NewOutcome.Holder);
	// The instance the next evaluation makes holds no input another rig or mesh set. It ends here, as at the node's
	// destruction, never on the release, whose tasks run at any time: the library admits no end of an instance beside its
	// rig's reserve, schedule or retire, which a frame end runs, and this thread is never inside one.
	Instance.Reset();
	const bool bRigLeft = Outcome.Rig.IsValid() && Outcome.Rig != NewOutcome.Rig;
	Outcome = MoveTemp(NewOutcome);
	// Behind the copy's reference ends, so the frame end the push lists finds the rig let go of where this held it last.
	if (bRigLeft)
	{
		BoundNode->MarkFrameEndDue();
	}
	Outputs.Reset();
	OutputRunEnds.Reset();
	Inputs.Reset();
	InputRunEnds.Reset();
	EvictedBelowLOD = FRL5RigLOD();
	bPoseStale = true;
	bOutcomeLogged = false;
}

bool FAnimNode_RL5::FBinding::PassThroughOnAnotherBoneLayout(const FRL5BindOutcome& Of, const FBoneContainer& RequiredBones)
{
	if (!Of.Holder.Mapping.IsValid() || !RequiredBones.IsValid() || Of.Holder.Mesh->IsBoneLayoutCurrent(RequiredBones.GetReferenceSkeleton()))
	{
		return false;
	}
	// Made whole ahead of the apply: Of may be the copy the apply replaces. The holder's capture stays, as a bind's pending
	// mapping keeps it.
	FRL5PublishedMapping CaptureAlone;
	CaptureAlone.Mesh = Of.Holder.Mesh;
	ApplyOutcome(FRL5BindOutcome{Of.Rig, MoveTemp(CaptureAlone), ERL5PassThrough::MappingPending, Of.RigResult, Of.MeshLOD, Of.MeshName});
	return true;
}

void FAnimNode_RL5::FBinding::MakeInstance()
{
	if (!Outcome.IsBound())
	{
		return;
	}
	const uint64 StartCycles = StartTestClock();
	Instance = FRL5RigInstance::Create(Outcome.Rig->GetRigLogic(), 1);
	ForTestRecord([StartCycles](FEvaluationRecord& Record)
	{
		++Record.NumCreates;
		Record.CreateSeconds += FPlatformTime::ToSeconds64(FPlatformTime::Cycles64() - StartCycles);
	});
}

void FAnimNode_RL5::FBinding::LogOutcome(int32 Threshold) const
{
	const FString On = Outcome.MeshName.ToString();
	if (Outcome.IsBound())
	{
		UE_LOGF(LogRL5, Verbose, "%ls: RigLogic 5 node bound: rig LOD count %u; LOD 0 %ls", *On, Outcome.Holder.Mapping->GetNumLODs(), *DescribeOutputs(Outcome, FRL5RigLOD()));
	}
	else if (Outcome.PassThrough == ERL5PassThrough::RigRefused)
	{
		UE_LOGF(LogRL5, Warning, "%ls: RigLogic 5 node passing the source pose through: %ls", *On, *UE::RL5Module::Private::DescribePassThrough(Outcome, Outcome.MeshLOD, Threshold));
	}
	else
	{
		UE_LOGF(LogRL5, Verbose, "%ls: RigLogic 5 node passing the source pose through: %ls", *On, *UE::RL5Module::Private::DescribePassThrough(Outcome, Outcome.MeshLOD, Threshold));
	}
}

bool FAnimNode_RL5::FBinding::CachePose(FAnimInstanceProxy* Proxy)
{
	const uint64 StartCycles = StartTestClock();
	// The joints listed here are read behind this guard alone: stale until it and the LOD pass.
	bPoseStale = true;
	const int32 HighestSlot = CacheBoneIndices(Proxy->GetRequiredBones(), FRL5MeshLOD{Proxy->GetLODLevel()});
	const int32 NumNeutral = Outcome.Rig->GetRigLogic().GetValues(rl5::AddressSpace::Transform).Num();
	const int32 NumDeltas = Instance->GetValues(rl5::AddressSpace::Transform).Num();
	const uint32 LaneStride = Instance->GetLibraryInstance().laneStride();
	const bool bOneLaneStride = LaneStride == 1u;
	const bool bHeld = HighestSlot == INDEX_NONE
		|| (HighestSlot < NumNeutral && rl5::address(static_cast<rl5::Slot>(HighestSlot), 0, LaneStride) < static_cast<std::size_t>(NumDeltas));
	// No LOD is set behind a guard's refusal.
	const rl5::Result Set = bOneLaneStride && bHeld ? Instance->GetLibraryInstance().setLOD(0u, RigLOD.Value) : rl5::Result();
	ForTestRecord([StartCycles](FEvaluationRecord& Record)
	{
		++Record.NumCachePoses;
		Record.CachePoseSeconds += FPlatformTime::ToSeconds64(FPlatformTime::Cycles64() - StartCycles);
	});
	// The instance's one lane strides 1, as the library lays an instance of one lane: the pose's write and read take that
	// stride as a constant. Another is a defect, said once, behind which the source pose is passed through.
	if (!ensureMsgf(bOneLaneStride, TEXT("a RigLogic 5 instance of one lane strides %u lanes"), LaneStride))
	{
		return false;
	}
	// A mapping made against this rig lists no slot past its values, which never shrink, and an instance at the rig's
	// generation holds every slot of them: a joint past either is a defect, said once, behind which the source pose is
	// passed through.
	if (!ensureMsgf(bHeld, TEXT("a RigLogic 5 pose's joints reach Transform slot %d, past the rig's %d values or its instance's %d"), HighestSlot, NumNeutral, NumDeltas))
	{
		return false;
	}
	// No input reaches a refusal - the lane is the instance's one, the instance is at the rig's generation (the caller
	// rebinds it first), the mapping's LOD is below the rig's number of LODs: one is a defect, said once, behind which the source
	// pose is passed through.
	if (!ensureMsgf(static_cast<bool>(Set), TEXT("a RigLogic 5 rig instance refused lane 0 at rig LOD %u: %s"), RigLOD.Value, *UE::RL5Module::Private::DescribeResult(Set)))
	{
		return false;
	}
	bPoseStale = false;
	return true;
}

int32 FAnimNode_RL5::FBinding::CacheBoneIndices(const FBoneContainer& RequiredBones, FRL5MeshLOD MeshLOD)
{
	const FRL5MeshMapping& Mapped = *Outcome.Holder.Mapping;
	RigLOD = FRL5RigLOD{FMath::Max(Mapped.GetRigLOD(MeshLOD, &Outcome.Rig->GetLODLimit()).Value, FMath::Min(EvictedBelowLOD.Value, Mapped.GetNumLODs() - 1u))};
	const TArray<FRL5JointMapping>& Joints = Mapped.GetLOD(RigLOD).Joints;
	Outputs.Reset();
	Inputs.Reset();
	NumWrittenOnBone.Reset();
	NumWrittenOnBone.SetNumZeroed(RequiredBones.GetCompactPoseNumBones());
	OrderedOutputs.Reset();
	int32 HighestSlot = INDEX_NONE;
	for (const FRL5JointMapping& Joint : Joints)
	{
		const FCompactPoseBoneIndex Bone = RequiredBones.MakeCompactPoseIndex(Joint.Bone);
		if (!Bone.IsValid())
		{
			continue;
		}
		if (Joint.Written != 0)
		{
			const uint64 Pass = static_cast<uint64>(NumWrittenOnBone[Bone.GetInt()]++);
			OrderedOutputs.Emplace((Pass << 16) | Joint.Written, FPoseJoint{Bone, Joint.Base, Joint.Written});
		}
		if (Joint.Read != 0)
		{
			Inputs.Add({Bone, Joint.Base, Joint.Read});
		}
		HighestSlot = FMath::Max(HighestSlot, static_cast<int32>(Joint.Base) + FRL5JointMapping::NumAttributes - 1);
	}
	// Stable: a key's joints stay in the mapping's order.
	Algo::StableSortBy(OrderedOutputs, [](const TPair<uint64, FPoseJoint>& Each) { return Each.Key; });
	Outputs.Reserve(OrderedOutputs.Num());
	for (const TPair<uint64, FPoseJoint>& Each : OrderedOutputs)
	{
		Outputs.Add(Each.Value);
	}
	FRL5MeshMapping::CacheRunEnds(MakeConstArrayView(Outputs), OutputRunEnds);
	// Each joint reads its own slots: the order of the reads changes no delta.
	Algo::StableSortBy(Inputs, [](const FPoseJoint& Each) { return Each.Attributes; });
	FRL5MeshMapping::CacheRunEnds(MakeConstArrayView(Inputs), InputRunEnds);
	return HighestSlot;
}

void FAnimNode_RL5::Evaluate_AnyThread(FPoseContext& Output)
{
	DECLARE_SCOPE_HIERARCHICAL_COUNTER_ANIMNODE(Evaluate_AnyThread)
	TRACE_CPUPROFILER_EVENT_SCOPE(FAnimNode_RL5::Evaluate_AnyThread);

	Source.Evaluate(Output);
	if (!Binding.IsValid())
	{
		INC_DWORD_STAT(STAT_RigLogic5_PassThroughNodeCount);
		return;
	}
	FBinding& Bound = *Binding;
	// Ahead of the LOD test: an outcome past the threshold is logged where the node evaluates.
	Bound.ApplyBindOutcome(Output.AnimInstanceProxy->GetRequiredBones());
	// A mesh LOD no frame end found real yet: the evaluation asks the look where the component's render time it loads
	// differs from the one it last loaded; the first evaluation behind an initialization, holding none, asks whatever it
	// loads. The time is the one the renderer writes at each draw and the component's tick reads for bRecentlyRendered,
	// loaded through the engine's atomic in the scene data, never the component's accessor, which reads its world and its
	// always-visible bit.
	// Relaxed: the time publishes nothing else, and a stale load defers the ask to an evaluation behind, which a later
	// draw's time reaches. The value loaded is the one stored, so a time moving behind the load differs at the next
	// evaluation: one more look, none lost. A latched head loads nothing; one never drawn asks nothing behind its first
	// look. Not asked: a head whose LOD needs a second look - a LOD Sync's measured LOD - drawn always visible by a
	// project's proxy of more than one LOD, whose time the renderer never writes, or not drawn itself while a drawn
	// driver measured it; a lone draw landing between the component's tick and this load, its look finding the bit
	// clear, until the next draw; a world time standing still while heads tick - a paused world that ticks while paused,
	// a time dilation of 0 where the world's minimum allows it -, every draw writing the same time: where the look of a
	// head first drawn then finds the bit clear, the head passes its source pose through until the time runs and its next
	// draw moves it.
	if (!Bound.BoundNode->ForNode.bMeshLODIsReal.load(std::memory_order_relaxed))
	{
		const FPrimitiveSceneInfoData* SceneInfoData = Bound.SceneInfoData;
		// No scene data: a constant, asked once.
		const float RenderTime = SceneInfoData == nullptr ? 0.0f
			: Bound.BoundNode->ForNode.bUsesRenderTimeOnScreen.load(std::memory_order_relaxed) ? SceneInfoData->GetLastRenderTimeOnScreen() : SceneInfoData->GetLastRenderTime();
		Bound.ForTestRecord([](FBinding::FEvaluationRecord& Record) { ++Record.NumRenderTimeLoads; });
		if (!Bound.LastSeenRenderTime.IsSet() || Bound.LastSeenRenderTime.GetValue() != RenderTime)
		{
			Bound.LastSeenRenderTime = RenderTime;
			Bound.BoundNode->MarkLookDue();
		}
	}
	// Past the threshold the node keeps what it holds; its update lets it go.
	if (!IsLODEnabled(Output.AnimInstanceProxy))
	{
		if (!Bound.bOutcomeLogged)
		{
			Bound.LogOutcome(GetLODThreshold());
			Bound.bOutcomeLogged = true;
		}
		INC_DWORD_STAT(STAT_RigLogic5_PassThroughNodeCount);
		return;
	}
	// An additive pose holds deltas, where the rig writes whole joint values.
	if (Output.ExpectsAdditivePose())
	{
		if (!Bound.bAdditiveLogged)
		{
			UE_LOGF(LogRL5, Warning, "%ls: RigLogic 5 node passing the source pose through: the pose it evaluates is additive", *Bound.Outcome.MeshName.ToString());
			Bound.bAdditiveLogged = true;
		}
		INC_DWORD_STAT(STAT_RigLogic5_PassThroughNodeCount);
		return;
	}

	if (!Bound.bOutcomeLogged)
	{
		Bound.LogOutcome(GetLODThreshold());
		Bound.bOutcomeLogged = true;
	}
	// A steady evaluation pays this one test; the instance is made in the branch it does not take.
	if (!Bound.Instance.IsValid())
	{
		Bound.MakeInstance();
		if (!Bound.Instance.IsValid())
		{
			if (Bound.Outcome.PassThrough == ERL5PassThrough::MappingPending)
			{
				INC_DWORD_STAT(STAT_RigLogic5_StaleEvaluateCount);
			}
			INC_DWORD_STAT(STAT_RigLogic5_PassThroughNodeCount);
			return;
		}
	}
	const FRL5RigLogic& RigLogic = Bound.Outcome.Rig->GetRigLogic();
	FRL5RigInstance& Instance = *Bound.Instance;
	if (Instance.GetLibraryInstance().generation() != RigLogic.GetLibraryRig().generation())
	{
		// The instance is this rig's and not null: only a defect refuses it a rebind or an evaluation, and the source
		// pose is passed through.
		const uint64 StartCycles = Bound.StartTestClock();
		const rl5::Result Rebound = RigLogic.Rebind(Instance);
		Bound.ForTestRecord([StartCycles](FBinding::FEvaluationRecord& Record)
		{
			++Record.NumRebinds;
			Record.RebindSeconds += FPlatformTime::ToSeconds64(FPlatformTime::Cycles64() - StartCycles);
		});
		if (!ensureMsgf(static_cast<bool>(Rebound), TEXT("a RigLogic 5 rig refused to rebind its instance: %s"), *UE::RL5Module::Private::DescribeResult(Rebound)))
		{
			INC_DWORD_STAT(STAT_RigLogic5_StaleEvaluateCount);
			INC_DWORD_STAT(STAT_RigLogic5_PassThroughNodeCount);
			return;
		}
		Bound.bPoseStale = true;
	}
	if (Bound.bPoseStale && !Bound.CachePose(Output.AnimInstanceProxy))
	{
		INC_DWORD_STAT(STAT_RigLogic5_StaleEvaluateCount);
		INC_DWORD_STAT(STAT_RigLogic5_PassThroughNodeCount);
		return;
	}
	SCOPE_CYCLE_COUNTER(STAT_RigLogic5_EvaluateTime);

	const FRL5MeshMapping& Mapped = *Bound.Outcome.Holder.Mapping;
	const uint32 LaneStride = Instance.GetLibraryInstance().laneStride();
	// Read at the listed joints alone, inside both by the cached pose's guard.
	const float* const Neutral = RigLogic.GetValues(rl5::AddressSpace::Transform).GetData();
	float* const Transforms = Instance.GetValues(rl5::AddressSpace::Transform).GetData();
	const auto ReadAndEvaluate = [&Bound, &Instance, &Output, &Mapped, &RigLogic, LaneStride, Neutral, Transforms]()
	{
		const uint64 ReadCycles = Bound.StartTestClock();
		{
			SCOPE_CYCLE_COUNTER(STAT_RigLogic5_ReadInputsTime);
			const FPoseContext& Input = Output;
			Mapped.ReadControls(Input.Curve, Instance.GetValues(rl5::AddressSpace::Control), LaneStride, ERL5ControlRange::Clamped);
			Mapped.ReadMasks(Input.Curve, Instance.GetValues(rl5::AddressSpace::Mask), LaneStride);
			FRL5MeshMapping::DecomposeRuns(MakeConstArrayView(Bound.Inputs), Bound.InputRunEnds, Input.Pose, Neutral, Transforms, 1u);
		}
		const uint64 EvaluateCycles = Bound.StartTestClock();
		rl5::Result Evaluated;
		{
			SCOPE_CYCLE_COUNTER(STAT_RigLogic5_EvaluateRigTime);
			Evaluated = RigLogic.Evaluate(Instance);
		}
		Bound.ForTestRecord([ReadCycles, EvaluateCycles](FBinding::FEvaluationRecord& Record)
		{
			Record.ReadInputsSeconds += FPlatformTime::ToSeconds64(EvaluateCycles - ReadCycles);
			Record.EvaluateRigSeconds += FPlatformTime::ToSeconds64(FPlatformTime::Cycles64() - EvaluateCycles);
		});
		return Evaluated;
	};

	rl5::Result Evaluated = ReadAndEvaluate();
	// A retire took RigLOD under a node back within its threshold ahead of the frame end that binds it, its bind having
	// waited past the threshold over the retire's publish: a stated outcome, not a defect. The node goes to the first LOD
	// the rig holds resident and evaluates there; where none is, the source pose passes. A LOD resident() answered Ok
	// for is refused by SetLOD only behind a defect, which CachePose's ensure names.
	if (Evaluated.status == rl5::Status::NotResident)
	{
		INC_DWORD_STAT(STAT_RigLogic5_EvictedLODEvaluateCount);
		uint32 Resident = Bound.RigLOD.Value + 1u;
		while (Resident <= RigLogic.GetLibraryRig().lods().last && !RigLogic.GetLibraryRig().resident(Resident))
		{
			++Resident;
		}
		if (Resident > RigLogic.GetLibraryRig().lods().last || Resident >= Mapped.GetNumLODs() || Resident > Bound.Outcome.Rig->GetLODLimit().Max)
		{
			INC_DWORD_STAT(STAT_RigLogic5_PassThroughNodeCount);
			return;
		}
		Bound.EvictedBelowLOD = FRL5RigLOD{Resident};
		if (!Bound.CachePose(Output.AnimInstanceProxy))
		{
			INC_DWORD_STAT(STAT_RigLogic5_StaleEvaluateCount);
			INC_DWORD_STAT(STAT_RigLogic5_PassThroughNodeCount);
			return;
		}
		Evaluated = ReadAndEvaluate();
		if (Evaluated.status == rl5::Status::NotResident)
		{
			INC_DWORD_STAT(STAT_RigLogic5_PassThroughNodeCount);
			return;
		}
	}
	if (!ensureMsgf(static_cast<bool>(Evaluated), TEXT("a RigLogic 5 rig refused to evaluate its instance: %s"), *UE::RL5Module::Private::DescribeResult(Evaluated)))
	{
		INC_DWORD_STAT(STAT_RigLogic5_StaleEvaluateCount);
		INC_DWORD_STAT(STAT_RigLogic5_PassThroughNodeCount);
		return;
	}

	const FRL5LODMapping& LOD = Mapped.GetLOD(Bound.RigLOD);
	const uint64 PoseCycles = Bound.StartTestClock();
	{
		SCOPE_CYCLE_COUNTER(STAT_RigLogic5_WritePoseTime);
		// The stride CachePose holds: the ten deltas' offsets are constants.
		FRL5MeshMapping::ComposeRuns(MakeConstArrayView(Bound.Outputs), Bound.OutputRunEnds, Neutral, Transforms, 1u, Output.Pose);
	}
	const uint64 CurvesCycles = Bound.StartTestClock();
	const bool bWritesCurves = LOD.WritesCurves();
	if (bWritesCurves)
	{
		SCOPE_CYCLE_COUNTER(STAT_RigLogic5_WriteCurvesTime);
		FRL5MeshMapping::WriteCurves(LOD.Curves, Instance.GetValues(rl5::AddressSpace::BlendShapeWeight), Instance.GetValues(rl5::AddressSpace::AnimatedMap), LaneStride, Output.Curve);
	}
	Bound.ForTestRecord([&Bound, &LOD, PoseCycles, CurvesCycles, bWritesCurves](FBinding::FEvaluationRecord& Record)
	{
		Record.WritePoseSeconds += FPlatformTime::ToSeconds64(CurvesCycles - PoseCycles);
		if (bWritesCurves)
		{
			++Record.NumCurveWrites;
			Record.WriteCurvesSeconds += FPlatformTime::ToSeconds64(FPlatformTime::Cycles64() - CurvesCycles);
		}
		++Record.NumEvaluations;
		Record.NumWrittenJoints += static_cast<uint64>(Bound.Outputs.Num());
		Record.NumWrittenMorphTargetCurves += static_cast<uint64>(LOD.NumMorphTargetCurves);
		Record.NumWrittenAnimatedMapCurves += static_cast<uint64>(LOD.NumAnimatedMapCurves);
	});

	INC_DWORD_STAT(STAT_RigLogic5_EvaluatedNodeCount);
	INC_DWORD_STAT_BY(STAT_RigLogic5_WrittenJointCount, Bound.Outputs.Num());
	INC_DWORD_STAT_BY(STAT_RigLogic5_WrittenMorphTargetCurveCount, LOD.NumMorphTargetCurves);
	INC_DWORD_STAT_BY(STAT_RigLogic5_WrittenAnimatedMapCurveCount, LOD.NumAnimatedMapCurves);
}

void FAnimNode_RL5::GatherDebugData(FNodeDebugData& DebugData)
{
	FString DebugLine = DebugData.GetNodeName(this);
	// The mesh LOD from where the proxy takes it: RigLOD and the pose joints are an evaluation's to write.
	const int32 MeshLOD = DebugData.AnimInstance->GetLODLevel();
	const int32 Threshold = GetLODThreshold();
	// The bound node's outcome, or the release it has not published yet: what the next evaluation evaluates.
	if (!IsBound())
	{
		FString Described = TEXT("not bound yet");
		if (Binding.IsValid())
		{
			const FRL5BoundNode& BoundNode = *Binding->BoundNode;
			const TOptional<FRL5MeshLOD> ReleasedAt = BoundNode.FindPendingRelease();
			Described = ReleasedAt.IsSet() ? UE::RL5Module::Private::DescribePassThrough(FRL5BindOutcome::MakeReleased(ReleasedAt.GetValue(), NAME_None), FRL5MeshLOD{MeshLOD}, Threshold)
				: UE::RL5Module::Private::DescribePassThrough(BoundNode.ForNode.Outcome, FRL5MeshLOD{MeshLOD}, Threshold);
		}
		DebugLine += FString::Printf(TEXT("(passing the source pose through: %s)"), *Described);
	}
	else if (Threshold != INDEX_NONE && MeshLOD > Threshold)
	{
		DebugLine += FString::Printf(TEXT("(passing the source pose through: %s)"), *UE::RL5Module::Private::DescribePastThreshold(MeshLOD, Threshold));
	}
	else
	{
		const FRL5BindOutcome& Bound = Binding->BoundNode->ForNode.Outcome;
		const FRL5RigLOD LOD = Bound.Holder.Mapping->GetRigLOD(FRL5MeshLOD{MeshLOD}, &Bound.Rig->GetLODLimit());
		DebugLine += FString::Printf(TEXT("(bound: rig LOD %u of %u %s)"), LOD.Value, Bound.Holder.Mapping->GetNumLODs(), *FBinding::DescribeOutputs(Bound, LOD));
	}
	DebugData.AddDebugItem(DebugLine);
	Source.GatherDebugData(DebugData);
}

FString FAnimNode_RL5::FBinding::DescribeOutputs(const FRL5BindOutcome& Of, FRL5RigLOD LOD)
{
	const FRL5LODMapping& Mapped = Of.Holder.Mapping->GetLOD(LOD);
	// The joints by the attributes written of them; one of none is read alone.
	int32 NumAll = 0;
	int32 NumTranslationAndRotation = 0;
	int32 NumRotation = 0;
	int32 NumOther = 0;
	int32 NumNone = 0;
	for (const FRL5JointMapping& Joint : Mapped.Joints)
	{
		if (Joint.Written == FRL5JointMapping::AllAttributes)
		{
			++NumAll;
		}
		else if (Joint.Written == (FRL5JointMapping::Translation | FRL5JointMapping::Rotation))
		{
			++NumTranslationAndRotation;
		}
		else if (Joint.Written == FRL5JointMapping::Rotation)
		{
			++NumRotation;
		}
		else if (Joint.Written != 0)
		{
			++NumOther;
		}
		else
		{
			++NumNone;
		}
	}
	return FString::Printf(TEXT("writes %d joints, %d morph target curves, %d animated map curves; joints by attributes written: %d all, %d translation and rotation, %d rotation alone, %d other, %d none"),
		Mapped.Joints.Num() - NumNone, Mapped.NumMorphTargetCurves, Mapped.NumAnimatedMapCurves, NumAll, NumTranslationAndRotation, NumRotation, NumOther, NumNone);
}
