// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "ExecutionEngine.h"
#include "Engine/World.h"
#include "ExecutionPhase.h"
#include "HAL/IConsoleManager.h"
#include "UObject/Package.h"
#include "VerseExecution.h"

#include UE_INLINE_GENERATED_CPP_BY_NAME(ExecutionEngine)

namespace
{
	bool bFlushPhysicsTransformsOnQuery = true;
	FAutoConsoleVariableRef CVarFlushPhysicsTransformsOnQuery(
		TEXT("SceneGraph.FlushPhysicsTransformsOnQuery"),
		bFlushPhysicsTransformsOnQuery,
		TEXT("If true, a physics query first pushes the frame's pending entity moves onto their bodies, so it sees them in the same frame. "
			 "If false, queries see the poses pushed at the last PrePhysicsTransformUpdated window, as before the flush existed."));
}

namespace UE::Entity::Private
{
	// The world kind shown after the world name on its dump box: the world type, or for a Game or PIE world its net mode,
	// which the editor derives from the play settings before any net driver exists. A packaged client's world is created
	// before its net driver is attached and reads Standalone here.
	FString WorldKindForDump(const UWorld& World)
	{
		switch (World.WorldType)
		{
			case EWorldType::Editor:
				return TEXT("Editor");
			case EWorldType::EditorPreview:
				return TEXT("Editor preview");
			case EWorldType::GamePreview:
				return TEXT("Game preview");
			case EWorldType::GameRPC:
				return TEXT("Game RPC");
			case EWorldType::Inactive:
				return TEXT("Inactive");
			default:
				break;
		}

		FString NetMode;
		switch (World.GetNetMode())
		{
			case NM_DedicatedServer:
				NetMode = TEXT("Server");
				break;
			case NM_ListenServer:
				NetMode = TEXT("Listen server");
				break;
			case NM_Client:
				NetMode = TEXT("Client");
				break;
			default:
				NetMode = TEXT("Standalone");
				break;
		}
		return World.WorldType == EWorldType::PIE ? FString::Printf(TEXT("PIE %d %s"), World.GetOutermost()->GetPIEInstanceID(), *NetMode) : NetMode;
	}
}

FWorldExecutionPhase::FWorldExecutionPhase()
{
	bCanEverTick = true;
	bStartWithTickEnabled = false;
}

void FWorldExecutionPhase::ExecuteTick(float DeltaTime, ELevelTick TickType, ENamedThreads::Type CurrentThread,	const FGraphEventRef& MyCompletionGraphEvent)
{
	if (ExecutionPhase)
	{
		ExecutionPhase->Continue(DeltaTime);
	}
}

FString FWorldExecutionPhase::DiagnosticMessage()
{
	return PhaseName;
}

FName FWorldExecutionPhase::DiagnosticContext(bool bDetailed)
{
	return FName(*PhaseName);
}

void FWorldExecutionPhase::Initialize(ULevel* Level, ETickingGroup InTickGroup, const FString& InPhaseName, IExecutionPhase* ChainAfterPhase, const FString& ExecutionPhaseName /*= FString()*/)
{
	TickGroup = InTickGroup;
	PhaseName = InPhaseName;
	RegisterTickFunction(Level);
	SetTickFunctionEnable(true);

	const FName GraphPhaseName(ExecutionPhaseName.IsEmpty() ? PhaseName : ExecutionPhaseName);
	if (ChainAfterPhase)
	{
		FExecutionPhaseDependencies Deps;
		Deps.RunAfterPhases.Add(ChainAfterPhase);
		ExecutionPhase = FContinuableExecutionPhase::Create(GraphPhaseName, Deps);
	}
	else
	{
		// The chain head owns the graph entry and must be stand alone:
		// worlds ticked outside of (or multiple times per) BeginFrame/EndFrame re-enter the completed graph from the top.
		ExecutionPhase = FStandAloneExecutionPhase::Create(GraphPhaseName);
	}
}

void FWorldExecutionPhase::Deinitialize(FExecutionManager* Manager)
{
	if (IsTickFunctionRegistered())
	{
		UnRegisterTickFunction();
	}

	IExecutionPhase::Destroy(ExecutionPhase, Manager);
}

UWorldExecutionSubsystem::~UWorldExecutionSubsystem()
{
}

bool UWorldExecutionSubsystem::DoesSupportWorldType(const EWorldType::Type WorldType) const
{
	// replace with !EWorldType::None
	return Super::DoesSupportWorldType(WorldType) || WorldType == EWorldType::Inactive || WorldType == EWorldType::EditorPreview || WorldType == EWorldType::GamePreview || WorldType == EWorldType::GameRPC;
}


void UWorldExecutionSubsystem::Initialize(FSubsystemCollectionBase& Collection)
{
	Super::Initialize(Collection);

	ExecutionSystem = UExecutionSubsystem::Get();

	TNotNull<const UWorld*> World = &GetWorldRef();
	const FString WorldName = World->GetName();
	ULevel* Level = World->PersistentLevel;

	// The world phases are continuable: their entry node is the continuation the ticks/delegates resume.
	// The PrePhysics tick runs the Gameplay window, created under its own graph phase name.
	PrePhysics.Initialize(Level, TG_PrePhysics, TEXT("PrePhysicsPhase_") + WorldName, nullptr, TEXT("PrePhysicsGameplayPhase_") + WorldName);

	// Window at the end of the PrePhysics tick, after the stand-alone TransformComputation graph ran:
	// consumers of the finalized transforms run in its Main sub phase, right before the physics simulation;
	// the rigid body push runs ahead of them from the Pre sub phase through PhysicsTransformUpdateLink.
	FExecutionPhaseDependencies TransformUpdatedDeps;
	TransformUpdatedDeps.RunAfterPhases.Add(PrePhysics.ExecutionPhase);
	PrePhysicsTransformUpdated = FCompositeExecutionPhase::Create(FName(TEXT("PrePhysicsTransformUpdatedPhase_") + WorldName), TransformUpdatedDeps);

	StartPhysics.Initialize(Level, TG_StartPhysics, TEXT("StartPhysicsPhase_") + WorldName, PrePhysicsTransformUpdated);
	DuringPhysics.Initialize(Level, TG_DuringPhysics, TEXT("DuringPhysicsPhase_") + WorldName, StartPhysics.ExecutionPhase);
	EndPhysics.Initialize(Level, TG_EndPhysics, TEXT("EndPhysicsPhase_") + WorldName, DuringPhysics.ExecutionPhase);
	PostPhysics.Initialize(Level, TG_PostPhysics, TEXT("PostPhysicsPhase_") + WorldName, EndPhysics.ExecutionPhase);
	// The EndFrame update can be triggered at any time in the frame (e.g. worlds ticked outside of BeginFrame/EndFrame): its stand alone graph can be entered at any time.
	EndFrame = FStandAloneCompositeExecutionPhase::Create(FName(TEXT("EndFrame") + WorldName));
	// Dump only: EndFrame is drawn after PostPhysics, the window it follows in practice; nothing orders the two graphs
	FExecutionManager::Get().DeclareDrawnAfter(EndFrame->GetBegin(), PostPhysics.ExecutionPhase->GetEnd());
	// Dump only: the world's graphs are boxed under the world name and kind, the labels inside dropping the name; one box per world
	FExecutionManager::Get().DeclareGroup(FName(*WorldName), UE::Entity::Private::WorldKindForDump(GetWorldRef()), { PrePhysics.ExecutionPhase->GetBegin(), EndFrame->GetBegin() });

	// Stand-alone graph computing the transform hierarchy; only signal dependencies may cross into it.
	// Linked twice a frame: at the entry of the TransformUpdated window (consumers read the finalized transforms before the sim)
	// and at the entry of the EndFrame window (late anim signals propagate before render consumption).
	TransformComputation = FStandAloneExecutionPhase::Create(FName(TEXT("TransformComputationPhase_") + WorldName));
	TransformComputationPrePhysicsLink = PrePhysicsTransformUpdated->GetPrePhase().RegisterGraphLink(FName(TEXT("TransformComputationPrePhysicsLink_") + WorldName), TransformComputation->GetBegin());
	TransformComputationEndFrameLink = EndFrame->GetPrePhase().RegisterGraphLink(FName(TEXT("TransformComputationEndFrameLink_") + WorldName), TransformComputation->GetBegin());

	PhysicsTransformUpdate = FStandAloneExecutionPhase::Create(FName(TEXT("PhysicsTransformUpdatePhase_") + WorldName));
	// Ordered after the TransformComputation link: two links in one sub phase are otherwise unordered
	FUpdateDependencies PhysicsTransformUpdateLinkDeps;
	PhysicsTransformUpdateLinkDeps.RunAfter.Add(TransformComputationPrePhysicsLink);
	PhysicsTransformUpdateLink = PrePhysicsTransformUpdated->GetPrePhase().RegisterGraphLink(FName(TEXT("PhysicsTransformUpdateLink_") + WorldName), PhysicsTransformUpdate->GetBegin(), PhysicsTransformUpdateLinkDeps);

	// @todo-ec: This is a system wide delegate but we register it 'per-world', update this once
	// we settle on whether the world ticks are integrated in the same graph or not
	// Currently this uses OnWorldTickEnd which runs on both the client and the server
	// Editor builds can update shaders very late in the frame so we need to run the EndFrame check after that in all situations
	// But dedicated servers never call OnWorldPreSendAllEndOfFrameUpdates and need to use OnWorldTickEnd
	if (World->GetNetMode() == NM_DedicatedServer)
	{
		EndFrameDelegateHandle = FWorldDelegates::OnWorldTickEnd.AddWeakLambda(this, [this](UWorld* InWorld, ELevelTick InTickType, float InDeltaSeconds)
		{
			if (InWorld == GetWorld())
			{
				EndFrame->Continue(InDeltaSeconds);
				PrunePlacedPhysicsTransformPushes();
			}
		});
	}
	else
	{
		EndFrameDelegateHandle = FWorldDelegates::OnWorldPreSendAllEndOfFrameUpdates.AddWeakLambda(this, [this](UWorld* InWorld)
		{
			if (InWorld == GetWorld())
			{
				EndFrame->Continue(InWorld->GetDeltaSeconds());
				PrunePlacedPhysicsTransformPushes();
			}
		});
	}

	TickEvents = NewObject<verse::tick_events>();
	TickEvents->Init(this);
}

void UWorldExecutionSubsystem::Deinitialize()
{
	ReleasePhases(ExecutionSystem->GetManager());

	ExecutionSystem = nullptr;
	TickEvents->DeInit();
	TickEvents = nullptr;
}

void UWorldExecutionSubsystem::BeginDestroy()
{
	// A world purged without CleanupWorld skips Deinitialize (see FSubsystemCollectionBase::~FSubsystemCollectionBase):
	// release the nodes while the manager is still reachable, a no-op after Deinitialize
	if (FExecutionManager* Manager = FExecutionManager::TryGet())
	{
		ReleasePhases(*Manager);
	}

	Super::BeginDestroy();
}

void UWorldExecutionSubsystem::ReleasePhases(FExecutionManager& Manager)
{
	UnregisterEndFrameDelegate();
	PendingPhysicsTransformPushes.Reset();

	// Links first, a dependent link before its anchor: they target the stand alone continuations and anchor into the other windows
	Manager.Unregister(PhysicsTransformUpdateLink);
	Manager.Unregister(TransformComputationPrePhysicsLink);
	Manager.Unregister(TransformComputationEndFrameLink);
	IExecutionPhase::Destroy(PhysicsTransformUpdate, &Manager);
	IExecutionPhase::Destroy(TransformComputation, &Manager);
	PrePhysics.Deinitialize(&Manager);
	IExecutionPhase::Destroy(PrePhysicsTransformUpdated, &Manager);
	StartPhysics.Deinitialize(&Manager);
	DuringPhysics.Deinitialize(&Manager);
	EndPhysics.Deinitialize(&Manager);
	PostPhysics.Deinitialize(&Manager);
	IExecutionPhase::Destroy(EndFrame, &Manager);
}

void UWorldExecutionSubsystem::UnregisterEndFrameDelegate()
{
	// Try removing from both as the net mode may not be correct at this point
	if (!FWorldDelegates::OnWorldTickEnd.Remove(EndFrameDelegateHandle))
	{
		FWorldDelegates::OnWorldPreSendAllEndOfFrameUpdates.Remove(EndFrameDelegateHandle);
	}
	EndFrameDelegateHandle.Reset();
}

void UWorldExecutionSubsystem::AddReferencedObjects(UObject* InThis, FReferenceCollector& Collector)
{
	Super::AddReferencedObjects(InThis, Collector);

	UWorldExecutionSubsystem* ExecutionSubsystem = (UWorldExecutionSubsystem*)InThis;
	check(ExecutionSubsystem);

	Collector.AddReferencedObject(ExecutionSubsystem->TickEvents, ExecutionSubsystem);
}

IExecutionRegistrar& UWorldExecutionSubsystem::GetPrePhysicsTransformUpdatedOrGlobal(const UWorld* World)
{
	const UWorldExecutionSubsystem* Subsystem = World ? World->GetSubsystem<UWorldExecutionSubsystem>() : nullptr;
	return GetPrePhysicsTransformUpdatedOrGlobal(Subsystem);
}

IExecutionRegistrar& UWorldExecutionSubsystem::GetPhysicsTransformUpdateOrGlobal(const UWorld* World)
{
	const UWorldExecutionSubsystem* Subsystem = World ? World->GetSubsystem<UWorldExecutionSubsystem>() : nullptr;
	if (IExecutionRegistrar* Phase = Subsystem ? Subsystem->GetPhysicsTransformUpdate() : nullptr)
	{
		return *Phase;
	}
	return FExecutionManager::Get();
}

void UWorldExecutionSubsystem::FlushPhysicsTransforms(const UWorld* World)
{
	if (!bFlushPhysicsTransformsOnQuery)
	{
		return;
	}

	UWorldExecutionSubsystem* Subsystem = World ? World->GetSubsystem<UWorldExecutionSubsystem>() : nullptr;
	if (Subsystem == nullptr)
	{
		return;
	}

	// TransformComputation first so the pushes read finalized hierarchy transforms. Run, not Continue: a query issued
	// while a graph is executing must not flush the signaled graphs mid-run (see FExecutionManager::RunStandAloneGraph).
	// A graph already running (the query came from one of its own nodes) is skipped: the query sees what was pushed so far.
	const float DeltaSeconds = World->GetDeltaSeconds();
	if (Subsystem->TransformComputation)
	{
		Subsystem->TransformComputation->Run(DeltaSeconds);
	}
	if (Subsystem->PhysicsTransformUpdate)
	{
		Subsystem->PhysicsTransformUpdate->Run(DeltaSeconds);
	}
	Subsystem->RunPendingPhysicsTransformPushes();
}

void UWorldExecutionSubsystem::AddPendingPhysicsTransformPush(const UWorld* World, const FUpdateConnector& Connector, TFunction<void()>&& Push)
{
	UWorldExecutionSubsystem* Subsystem = World ? World->GetSubsystem<UWorldExecutionSubsystem>() : nullptr;
	// A deinitialized subsystem has no manager left to ask about placement, so it takes no new pushes
	if (Subsystem == nullptr || Subsystem->ExecutionSystem == nullptr || !Connector.IsConnected())
	{
		return;
	}

	// One push per node: a second hand-over for the same connector replaces the first
	Subsystem->PendingPhysicsTransformPushes.Add(FUpdateConnectorWeak(Connector), MoveTemp(Push));
}

void UWorldExecutionSubsystem::RemovePendingPhysicsTransformPush(const UWorld* World, const FUpdateConnector& Connector)
{
	UWorldExecutionSubsystem* Subsystem = World ? World->GetSubsystem<UWorldExecutionSubsystem>() : nullptr;
	if (Subsystem == nullptr)
	{
		return;
	}

	Subsystem->PendingPhysicsTransformPushes.Remove(FUpdateConnectorWeak(Connector));
}

void UWorldExecutionSubsystem::PrunePlacedPhysicsTransformPushes()
{
	if (PendingPhysicsTransformPushes.IsEmpty())
	{
		return;
	}

	// No manager (the subsystem is deinitialized) means no node can be awaiting placement any more
	const FExecutionManager* Manager = ExecutionSystem ? ExecutionSystem->TryGetManager() : nullptr;
	if (Manager == nullptr)
	{
		PendingPhysicsTransformPushes.Reset();
		return;
	}

	// A placed node is the graph's from now on; a stale connector has no node left to push for
	for (auto It = PendingPhysicsTransformPushes.CreateIterator(); It; ++It)
	{
		if (!Manager->IsAwaitingPlacement(It.Key()))
		{
			It.RemoveCurrent();
		}
	}
}

void UWorldExecutionSubsystem::RunPendingPhysicsTransformPushes()
{
	PrunePlacedPhysicsTransformPushes();
	if (PendingPhysicsTransformPushes.IsEmpty())
	{
		return;
	}

	// Run from a copy: a push is free to add or remove entries
	TArray<TFunction<void()>, TInlineAllocator<8>> Pushes;
	Pushes.Reserve(PendingPhysicsTransformPushes.Num());
	for (const TPair<FUpdateConnectorWeak, TFunction<void()>>& Pending : PendingPhysicsTransformPushes)
	{
		Pushes.Add(Pending.Value);
	}
	for (const TFunction<void()>& Push : Pushes)
	{
		Push();
	}
}

IExecutionRegistrar& UWorldExecutionSubsystem::GetTransformComputationOrGlobal(const UWorld* World)
{
	const UWorldExecutionSubsystem* Subsystem = World ? World->GetSubsystem<UWorldExecutionSubsystem>() : nullptr;
	return GetTransformComputationOrGlobal(Subsystem);
}

IExecutionRegistrar& UWorldExecutionSubsystem::GetEndFrameOrGlobal(const UWorld* World)
{
	const UWorldExecutionSubsystem* Subsystem = World ? World->GetSubsystem<UWorldExecutionSubsystem>() : nullptr;
	if (ICompositeExecutionPhase* Phase = Subsystem ? Subsystem->GetEndFrame() : nullptr)
	{
		return Phase->GetMainPhase();
	}
	return FExecutionManager::Get();
}
