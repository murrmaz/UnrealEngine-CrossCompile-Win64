// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "MassCharacterSubsystem.h"
#include "MassWorldUtils.h"

#include "MassCharacterAttachmentTypes.h"
#include "MassCharacterTypes.h"
#include "CoreGlobals.h"
#include "Misc/DataValidation.h"
#include "Animation/Skeleton.h"
#include "Engine/SkeletalMesh.h"
#include "Engine/SkeletalMeshSocket.h"
#include "Engine/SkinnedAsset.h"
#include "Rendering/SkeletalMeshLODRenderData.h"
#include "Rendering/SkeletalMeshRenderData.h"
#include "Engine/World.h"
#include "ReferenceSkeleton.h"
#include "GameFramework/Character.h"
#include "GameFramework/PlayerController.h"
#include "Iris/ReplicationSystem/ReplicationSystem.h"
#include "Iris/ReplicationSystem/ReplicationSystemDelegates.h"
#include "Mass/EntityView.h"
#include "MassActorSubsystem.h"
#include "MassAgentComponent.h"
#include "MassCharacterCVarRegistry.h"
#include "MassCharacterFragments.h"
#include "MassCharacterGridFilter.h"
#include "MassCharacterProcessors.h"
#include "MassCharacterSettings.h"
#include "MassCharacterVisualizationHandler.h"
#include "MassEntityConfigAsset.h"
#include "MassNetClientSubsystem.h"
#include "MassNetProxy.h"
#include "MassNetServerSubsystem.h"
#include "MassNetworkFragments.h"
#include "MassRepresentationFragments.h"
#include "MassRepresentationSubsystem.h"
#include "MassSimulationSubsystem.h"
#include "MassSpawnerSubsystem.h"
#include "MassVisualizationComponent.h"
#include "Net/Iris/ReplicationSystem/EngineReplicationBridge.h"
#include "Net/Iris/ReplicationSystem/ReplicationSystemUtil.h"
#include "SkinnedAssetEngineFunctions.h"
#include "Templates/Function.h"

// Register the FMassSystem wrapper so Mass processor subsystem requirements resolve to it.
UE_DEFINE_MASS_SUBSYSTEM_WRAPPER(UMassCharacterSubsystem, FMassSystem_MassCharacterSubsystem);

DEFINE_LOG_CATEGORY(LogMassCharacters);

namespace UE::MassCharacters::CVars
{
	static int32 MaxEntityCreationWaitFrames = 300;
	static FAutoConsoleVariableRef CVarMaxEntityCreationWaitFrames(
		TEXT("mass.characters.MaxEntityCreationWaitFrames"),
		MaxEntityCreationWaitFrames,
		TEXT("Frames a character component may stay deferred by GetEntityCreationDecision before its entity is created anyway. ")
		TEXT("0 disables the timeout."),
		ECVF_Default);
}

const TArray<UMassCharacterSubsystem::FPawnReplicationUpdateInfo>& UMassCharacterSubsystem::GetPendingPawnReplicationUpdateInfos()
{
	return PendingPawnReplicationUpdateInfos;
}

void UMassCharacterSubsystem::ClearPendingPawnReplicationUpdateInfos()
{
	PendingPawnReplicationUpdateInfos.Reset();
}

const TArray<UE::Net::FNetRefHandle>& UMassCharacterSubsystem::GetPendingAlwaysReplicatedRefHandles() const
{
	return PendingAlwaysReplicatedRefHandles;
}

void UMassCharacterSubsystem::ClearPendingAlwaysReplicatedRefHandles()
{
	PendingAlwaysReplicatedRefHandles.Reset();
}

void UMassCharacterSubsystem::Initialize(FSubsystemCollectionBase& Collection)
{
	Super::Initialize(Collection);

	UWorld* World = GetWorld();
	check(World);
	EntityManager = UE::Mass::Utils::GetEntityManagerChecked(*World).AsShared();
	
	SpawnerSystem = Collection.InitializeDependency<UMassSpawnerSubsystem>();
	SimulationSystem = Collection.InitializeDependency<UMassSimulationSubsystem>();
	
	SimulationSystem->GetOnProcessingPhaseStarted(EMassProcessingPhase::PrePhysics)
		.AddUObject(this, &ThisClass::OnProcessingPhaseStarted, EMassProcessingPhase::PrePhysics);
	
	OverrideSubsystemTraits<UMassCharacterSubsystem>(Collection);
}

void UMassCharacterSubsystem::PostInitialize()
{
	Super::PostInitialize();

	UWorld* World = GetWorld();
	check(World);

	for (const TSoftObjectPtr<UMassEntityConfigAsset>& CharacterEntityConfig : GetDefault<UMassCharacterSettings>()->CharacterEntityConfigsToRegister)
	{
		if (UMassEntityConfigAsset* ResolvedEntityConfig = CharacterEntityConfig.LoadSynchronous())
		{
			RegisteredEntityConfigs.AddUnique(ResolvedEntityConfig);
			// GetOrCreateEntityTemplate actually registers our template ID which is needed for replication to work.
			// Unused variable with return value is here to suppress IDE warnings about unused return value.
			const FMassEntityTemplate& EntityTemplate = ResolvedEntityConfig->GetOrCreateEntityTemplate(*World);
		}
	}

}

void UMassCharacterSubsystem::OnWorldBeginPlay(UWorld& InWorld)
{
	Super::OnWorldBeginPlay(InWorld);

	// Subscribe to the MassIrisReplication proxy lifecycle so NetIDs flow between the server entity and
	// its client proxy entity. The server subsystem exists on server/listen worlds, the client subsystem
	// on worlds that receive proxies (a listen server has both).
	if (UMassNetServerSubsystem* ServerSubsystem = UWorld::GetSubsystem<UMassNetServerSubsystem>(&InWorld))
	{
		ServerProxyAllocatedHandle = ServerSubsystem->OnServerProxyAllocated.AddUObject(
			this, &UMassCharacterSubsystem::HandleServerProxyAllocated);
	}
	if (UMassNetClientSubsystem* ClientSubsystem = UWorld::GetSubsystem<UMassNetClientSubsystem>(&InWorld))
	{
		ClientProxyAttachedHandle = ClientSubsystem->OnClientProxyAttached.AddUObject(
			this, &UMassCharacterSubsystem::HandleClientProxyAttached);
		VisInitBindingRequirements.Initialize(EntityManager.ToSharedRef());
		UMassCharacterVisInitProcessor::AddBindingRequirements(VisInitBindingRequirements);
		ClientProxyObjectRefsAppliedHandle = ClientSubsystem->OnClientProxyObjectRefsApplied.AddUObject(
			this, &UMassCharacterSubsystem::RequestVisualizationInit);
	}
}

void UMassCharacterSubsystem::Deinitialize()
{
	if (UWorld* World = GetWorld())
	{
		if (UMassNetServerSubsystem* ServerSubsystem = UWorld::GetSubsystem<UMassNetServerSubsystem>(World))
		{
			ServerSubsystem->OnServerProxyAllocated.Remove(ServerProxyAllocatedHandle);
		}
		if (UMassNetClientSubsystem* ClientSubsystem = UWorld::GetSubsystem<UMassNetClientSubsystem>(World))
		{
			ClientSubsystem->OnClientProxyAttached.Remove(ClientProxyAttachedHandle);
			ClientSubsystem->OnClientProxyObjectRefsApplied.Remove(ClientProxyObjectRefsAppliedHandle);
		}
	}

	if (AreDescCachesCurrent())
	{
		for (const TPair<TObjectKey<UMassCharacterISKMDataAsset>, FSkinnedMeshInstanceVisualizationDescHandle>& Entry : BodyDescHandles)
		{
			if (Entry.Value.IsValid())
			{
				UnpinSkinnedMeshVisualizationDesc(Entry.Value);
			}
		}
		for (const TPair<TObjectKey<UObject>, FSkinnedMeshInstanceVisualizationDescHandle>& Entry : DescHandlesByKeyObject)
		{
			UnpinSkinnedMeshVisualizationDesc(Entry.Value);
		}
		for (const TPair<FMassCharacterAttachmentSetId, FSkinnedMeshInstanceVisualizationDescHandle>& Entry : AttachmentDescHandles)
		{
			UnpinSkinnedMeshVisualizationDesc(Entry.Value);
		}
	}
	DescHandlesByKeyObject.Reset();
	RegisteredEntityConfigs.Reset();
	BodyDescHandles.Reset();
	AttachmentDescHandles.Reset();
	AttachmentSetUsableOnBody.Reset();
	BoundKeys.Reset();
	LoggedUnregisteredSetIds.Reset();
	DescCacheComponent.Reset();
	DescCacheClearAllCount = 0;
	bRebindAllPending = false;
	AttachmentSets.Reset();
	LoggedInvalidVisualizationObjects.Reset();

	UnsubscribeFromReplicationSystem();
	// The flag is meaningless past teardown, no processor will consume it.
	bFullResetPending = false;

	ClientConfigs.Reset();
	PendingReplicationInit.Reset();

	Super::Deinitialize();
}

void UMassCharacterSubsystem::HandleServerProxyAllocated(FMassEntityHandle EntityHandle, UMassNetGenericProxy* Proxy)
{
	// Fires from inside the registration processor's ForEachEntityChunk (read-only entity access only).
	// Writing Proxy->EntityNetID is a UObject write and safe here; the core factory serializes it into
	// the creation header for the client.
	if (Proxy == nullptr || !EntityManager.IsValid())
	{
		return;
	}

	const FMassNetworkIDFragment* NetIDFragment = EntityManager->GetFragmentDataPtr<FMassNetworkIDFragment>(EntityHandle);
	if (NetIDFragment != nullptr && NetIDFragment->NetID.IsValid())
	{
		Proxy->EntityNetID = NetIDFragment->NetID;
	}
	else
	{
		// The NetID is assigned by UMassNetworkIDFragmentInitializer before the proxy is allocated. Proxy
		// allocation fires once per entity with no retry, so a miss here permanently leaves the client
		// entity's NetID unbound and its pawn/entity correlation unresolved; warn so a future ordering
		// regression is visible rather than silent.
		UE_LOGF(LogMassCharacters, Warning, "MassCharacter proxy allocated before its FMassNetworkIDFragment NetID was assigned (entity %d); client pawn correlation will not resolve for this entity.", EntityHandle.Index);
	}
}

void UMassCharacterSubsystem::HandleClientProxyAttached(UMassNetGenericProxy* Proxy)
{
	// Proxy->EntityNetID is populated from the creation header before this fires, so it is valid to read
	// even though Iris has not yet applied the initial replicated state. Writing it into the client
	// entity's fragment lets the pawn/entity correlation (ReplicatedPawns) resolve.
	if (Proxy == nullptr || !Proxy->EntityNetID.IsValid() || !Proxy->ClientEntityHandle.IsValid() || !EntityManager.IsValid())
	{
		return;
	}

	if (FMassNetworkIDFragment* NetIDFragment = EntityManager->GetFragmentDataPtr<FMassNetworkIDFragment>(Proxy->ClientEntityHandle))
	{
		NetIDFragment->NetID = Proxy->EntityNetID;
	}
}

void UMassCharacterSubsystem::RequestVisualizationInit(UMassNetGenericProxy* Proxy)
{
	if (Proxy == nullptr || !EntityManager.IsValid() || !EntityManager->IsEntityActive(Proxy->ClientEntityHandle))
	{
		return;
	}

	const FMassArchetypeHandle ArchetypeHandle = EntityManager->GetArchetypeForEntity(Proxy->ClientEntityHandle);
	if (!VisInitBindingRequirements.DoesArchetypeMatchRequirements(ArchetypeHandle))
	{
		return;
	}

	const FMassEntityView EntityView(*EntityManager, Proxy->ClientEntityHandle);
	if (EntityView.HasTag<FMassCharacterClientVisInitTag>())
	{
		return;
	}

	// Updates to other references leave a bound entity's key unchanged, so they skip the tag round trip.
	const FMassCharacterVisualizationFragment& VisualizationFragment = EntityView.GetFragmentData<FMassCharacterVisualizationFragment>();
	if (!IsBoundToCurrentVisualization(VisualizationFragment))
	{
		// Fires inside UMassNetClientApplyProcessor, so the tag lands with the next command flush.
		EntityManager->Defer().AddTag<FMassCharacterClientVisInitTag>(Proxy->ClientEntityHandle);
	}
}

namespace UE::MassCharacters::Private
{
/** Moves components satisfying IsReady to the front of InOutQueue and returns how many there are.
 *  Relative order is preserved within both groups. */
static int32 StablePartitionReadyComponents(
	TArray<UMassCharacterComponent*>& InOutQueue,
	TFunctionRef<bool(const UMassCharacterComponent*)> IsReady)
{
	TArray<UMassCharacterComponent*, TInlineAllocator<16>> NotReady;
	int32 ReadyCount = 0;

	for (UMassCharacterComponent* Component : InOutQueue)
	{
		if (IsReady(Component))
		{
			InOutQueue[ReadyCount++] = Component;
		}
		else
		{
			NotReady.Add(Component);
		}
	}

	for (int32 Index = 0; Index < NotReady.Num(); ++Index)
	{
		InOutQueue[ReadyCount + Index] = NotReady[Index];
	}

	return ReadyCount;
}

/** True when Component's decision can be acted on this phase: anything but Defer, or a Defer that has
 *  lasted longer than MaxWaitFrames (0 disables the timeout). */
static bool IsDecidedOrTimedOut(const UMassCharacterComponent* Component, int32 MaxWaitFrames)
{
	if (Component->GetEntityCreationDecision() != EMassEntityCreationDecision::Defer)
	{
		return true;
	}

	if (MaxWaitFrames > 0 && GFrameCounter - Component->GetFrameQueuedForEntityCreation() > static_cast<uint64>(MaxWaitFrames))
	{
		UE_LOGF(LogMassCharacters, Warning,
			"Character component on %ls was still deferring entity creation after %d frames. Creating its entity anyway.",
			*GetNameSafe(Component->GetOwner()), MaxWaitFrames);
		return true;
	}

	return false;
}
}

FMassEntityTemplateID UMassCharacterSubsystem::RegisterCharacterComponent(UMassCharacterComponent* CharacterComponent)
{
	AActor* AgentActor = CharacterComponent->GetOwner();
	check(AgentActor);
	UWorld* World = AgentActor->GetWorld();
	check(World);

	if (World->GetNetMode() >= NM_Client)
	{
		// We only register character entities in the server.
		return FMassEntityTemplateID();
	}

	TObjectPtr<const UMassEntityConfigAsset> EntityConfigAsset = CharacterComponent->EntityConfigAsset;
	if (!EntityConfigAsset)
	{
		UE_LOGF(LogMassCharacters, Error, "Invalid Entity Config Asset for component [%ls]", *GetNameSafe(CharacterComponent));
		return FMassEntityTemplateID();
	}

	const FMassEntityConfig& EntityConfig = EntityConfigAsset->GetConfig();
	const FMassEntityTemplate& EntityTemplate = EntityConfig.GetOrCreateEntityTemplate(*World);

	// Deciding now keeps a component that will decline off the grid filter entirely, so clients never
	// lose the owner to a join that is undone a phase later.
	if (CharacterComponent->GetEntityCreationDecision() == EMassEntityCreationDecision::Decline)
	{
		CharacterComponent->DeclineMassEntity(this);
		return EntityTemplate.GetTemplateID();
	}

	TArray<UMassCharacterComponent*>& AgentQueue = PendingCharacterEntities.FindOrAdd(EntityTemplate.GetTemplateID());
	
	check(AgentQueue.Find(CharacterComponent) == INDEX_NONE);
	AgentQueue.Add(CharacterComponent);

	CharacterComponent->SetPendingEntityCreation();

	return EntityTemplate.GetTemplateID();
}

void UMassCharacterSubsystem::UnregisterCharacterComponent(UMassCharacterComponent* CharacterComponent)
{
	if (CharacterComponent->GetEntityHandle().IsValid())
	{
		// the entity has already been created. Destroy!
		FMassEntityHandle Entity = CharacterComponent->GetEntityHandle();
		// Clearing the entity before it become invalid as the clear contains notifications
		CharacterComponent->ClearEntityHandle();

		// Destroy the entity.
		// The template is not needed for destruction, and a module unload can have already dropped it.
		if (EntityManager->RequiresDeferredCommands())
		{
			// need to request via command buffer since we can't move entities while processing is happening
			EntityManager->Defer().DestroyEntity(Entity);
		}
		else
		{
			SpawnerSystem->DestroyEntities(TArrayView<FMassEntityHandle>(&Entity, 1));
		}
	}
	else if (CharacterComponent->GetCurrentState() == UMassCharacterComponent::EEntityState::EntityPendingCreation)
	{
		// hasn't been registered yet. Just remove it from the queue
		TArray<UMassCharacterComponent*>* AgentQueuePtr = PendingCharacterEntities.Find(CharacterComponent->GetTemplateID());
		if (ensureMsgf(AgentQueuePtr, TEXT("Trying to remove an agent component from initialization queue but there is no queue")))
		{
			ensureMsgf(AgentQueuePtr->Remove(CharacterComponent), TEXT("Trying to remove an agent component from initialization queue it's missing from the queue"));
		}
		
		CharacterComponent->EntityCreationAborted();
	}
}

void UMassCharacterSubsystem::NotifyCharacterComponentReplicated(UMassCharacterComponent* CharacterComponent)
{
	ReplicatedPawns.Add(CharacterComponent->GetNetID(), CharacterComponent);
}

void UMassCharacterSubsystem::NotifyCharacterComponentDestroyed(const UMassCharacterComponent* CharacterComponent)
{
	ReplicatedPawns.Remove(CharacterComponent->GetNetID());
}

void UMassCharacterSubsystem::SetLocalVisualizationDisabledForEntity(FMassNetworkID EntityNetID, bool bDisabled)
{
	if (!EntityNetID.IsValid())
	{
		return;
	}

	if (bDisabled)
	{
		LocallyDisabledVisualizations.Add(EntityNetID);
	}
	else
	{
		LocallyDisabledVisualizations.Remove(EntityNetID);
	}
}

bool UMassCharacterSubsystem::IsLocalVisualizationDisabledForEntity(FMassNetworkID EntityNetID) const
{
	return LocallyDisabledVisualizations.Contains(EntityNetID);
}

bool UMassCharacterSubsystem::IsPawnLocallySpawnedForEntity(FMassNetworkID EntityNetID) const
{
	QUICK_SCOPE_CYCLE_COUNTER(IsPawnLocallySpawnedForEntity)

	const TWeakObjectPtr<UMassCharacterComponent>* ComponentPtr = ReplicatedPawns.Find(EntityNetID);
	return ComponentPtr && ComponentPtr->IsValid();
}

bool UMassCharacterSubsystem::IsPawnVisualizationReadyForEntity(FMassNetworkID EntityNetID) const
{
	if (!IsPawnLocallySpawnedForEntity(EntityNetID))
	{
		return false;
	}

	TWeakObjectPtr<UMassCharacterComponent> CharacterComponent = ReplicatedPawns.FindChecked(EntityNetID);
	if (!CharacterComponent->UpdateCosmeticsReadyState()) 
	{
		return false;
	}

	return true;
}

void UMassCharacterSubsystem::SetPawnVisualizationEnabledForEntity(FMassNetworkID EntityNetID, bool bVisible)
{
	if (!IsPawnVisualizationReadyForEntity(EntityNetID))
	{
		return;
	}

	TWeakObjectPtr<UMassCharacterComponent> CharacterComponent = ReplicatedPawns.FindChecked(EntityNetID);
	CharacterComponent->SetSkeletalMeshVisibility(bVisible ?
		EMassCharacterSkeletalMeshVisibility::Visible :
		EMassCharacterSkeletalMeshVisibility::Hidden);
}

FTransform UMassCharacterSubsystem::GetSpawnedPawnTransformForEntity(FMassNetworkID EntityNetID) const
{
	QUICK_SCOPE_CYCLE_COUNTER(GetSpawnedPawnTransformForEntity)
	
	if (!IsPawnLocallySpawnedForEntity(EntityNetID))
	{
		return FTransform::Identity;
	}

	TWeakObjectPtr<UMassCharacterComponent> CharacterComponent = ReplicatedPawns.FindChecked(EntityNetID);
	if (ACharacter* CharacterOwner = CharacterComponent->GetOwner<ACharacter>())
	{
		QUICK_SCOPE_CYCLE_COUNTER(FixHeight)

		FTransform ActorTransform = CharacterOwner->GetTransform();
		if (const USceneComponent* RootComp = CharacterOwner->GetRootComponent())
		{
			const float HalfHeight = RootComp->Bounds.BoxExtent.Z;
			ActorTransform.AddToTranslation(FVector(0, 0, -HalfHeight));
		}

		return ActorTransform;
	}

	if (CharacterComponent->GetOwner())
	{
		return CharacterComponent->GetOwner()->GetTransform();
	}

	return FTransform::Identity;
}

bool UMassCharacterSubsystem::IsPawnVisualizationEnabledForEntity(FMassNetworkID EntityNetID) const
{
	if (!IsPawnLocallySpawnedForEntity(EntityNetID))
	{
		return false;
	}
	TWeakObjectPtr<UMassCharacterComponent> CharacterComponent = ReplicatedPawns.FindChecked(EntityNetID);
	return CharacterComponent->IsSkeletalMeshVisible();
}

ACharacter* UMassCharacterSubsystem::GetPawnForEntity(FMassNetworkID EntityNetID) const
{
	TWeakObjectPtr<UMassCharacterComponent> ReplicatedComponent = ReplicatedPawns.FindRef(EntityNetID);
	if (!ReplicatedComponent.IsValid())
	{
		return nullptr;
	}

	AActor* Owner = ReplicatedComponent->GetOwner();
	return IsValid(Owner) ? Cast<ACharacter>(Owner) : nullptr;
}

bool UMassCharacterSubsystem::UpdatePawnVisualizationStatus(FMassNetworkID EntityNetID, ACharacter*& OutPawn)
{
	OutPawn = nullptr;

	const TWeakObjectPtr<UMassCharacterComponent>* ComponentPtr = ReplicatedPawns.Find(EntityNetID);
	if (!ComponentPtr || !ComponentPtr->IsValid())
	{
		return false;
	}

	UMassCharacterComponent* CharacterComponent = ComponentPtr->Get();
	const bool bReady = CharacterComponent->UpdateCosmeticsReadyState();

	CharacterComponent->SetSkeletalMeshVisibility(bReady ?
		EMassCharacterSkeletalMeshVisibility::Visible :
		EMassCharacterSkeletalMeshVisibility::Hidden);

	if (!bReady)
	{
		return false;
	}

	AActor* Owner = CharacterComponent->GetOwner();
	OutPawn = IsValid(Owner) ? Cast<ACharacter>(Owner) : nullptr;
	return OutPawn != nullptr;
}

void UMassCharacterSubsystem::OnProcessingPhaseStarted(const float DeltaSeconds, const EMassProcessingPhase Phase)
{
	switch (Phase)
	{
	case EMassProcessingPhase::PrePhysics:
		SyncReplicationSystemSubscription();

		// initialize what needs initialization
		if (PendingCharacterEntities.Num() > 0)
		{
			HandlePendingInitialization();
		}
		break;
	default:
		// unhandled phases, by design, not every phase needs to be handled by the Actor subsystem
		break;
	}
}

void UMassCharacterSubsystem::SyncReplicationSystemSubscription()
{
	// SubscribedReplicationSystem.Get() returns nullptr immediately after destruction: DestroyReplicationSystem
	// calls MarkAsGarbage synchronously on GT, and TWeakObjectPtr also catches slot reuse via the serial bump.
	UReplicationSystem* CurrentRepSystem = UE::Net::FReplicationSystemUtil::GetReplicationSystem(GetWorld());
	UReplicationSystem* CachedRepSystem = SubscribedReplicationSystem.Get();

	// Invariant: cached pointer and delegate handle move together via Subscribe/Unsubscribe.
	checkSlow(CachedRepSystem == nullptr || ConnectionRemovedHandle.IsValid());

	// Already subscribed to the active ReplicationSystem (common case).
	if (CurrentRepSystem != nullptr && CurrentRepSystem == CachedRepSystem && ConnectionRemovedHandle.IsValid())
	{
		return;
	}

	// Our subscription (if any) is no longer valid against CurrentRepSystem.
	// OR is required: after destroy, CachedRepSystem is null but the handle remains valid.
	if (ConnectionRemovedHandle.IsValid() || CachedRepSystem != nullptr)
	{
		UnsubscribeFromReplicationSystem();
	}

	if (CurrentRepSystem != nullptr)
	{
		SubscribeToReplicationSystem(CurrentRepSystem);
	}
}

void UMassCharacterSubsystem::UnsubscribeFromReplicationSystem()
{
	if (UReplicationSystem* CachedRepSystem = SubscribedReplicationSystem.Get())
	{
		if (ConnectionRemovedHandle.IsValid())
		{
			CachedRepSystem->GetDelegates().OnConnectionRemoved().Remove(ConnectionRemovedHandle);
		}
	}
	ConnectionRemovedHandle.Reset();
	SubscribedReplicationSystem = nullptr;

	// Drop queued state that referenced the old system. Per-entity cleanup is deferred to the
	// processor via bFullResetPending because it requires entity iteration.
	PendingPawnReplicationUpdateInfos.Reset();
	PendingAlwaysReplicatedRefHandles.Reset();
	PendingConnectionRemovals.Reset();
	bFullResetPending = true;
}

void UMassCharacterSubsystem::SubscribeToReplicationSystem(UReplicationSystem* RepSystem)
{
	ConnectionRemovedHandle = RepSystem->GetDelegates().OnConnectionRemoved().AddUObject(
		this, &UMassCharacterSubsystem::HandleIrisConnectionRemoved);
	SubscribedReplicationSystem = RepSystem;
}

void UMassCharacterSubsystem::HandleIrisConnectionRemoved(UE::Net::FConnectionHandle ConnectionHandle)
{
	checkf(IsInGameThread(), TEXT("UMassCharacterSubsystem does not support OnConnectionRemoved being fired off the game thread."));

	// No lock on the queues mutated below: the consuming processor is GT-pinned.

	// Per ReplicationSystemDelegates.h, OnConnectionRemoved is parent-only today; guard against future child broadcasts.
	if (!ConnectionHandle.IsParentConnection())
	{
		return;
	}

	const uint32 ConnectionId = ConnectionHandle.GetParentConnectionId();

	// Strip queued replication updates synchronously so the next Iris Filter pass cannot apply them
	// to a fresh connection that recycles the same slot.
	PendingPawnReplicationUpdateInfos.RemoveAll(
		[ConnectionId](const FPawnReplicationUpdateInfo& Info)
		{
			return Info.ConnectionId == ConnectionId;
		});

	// Queue per-entity PawnSpawnTime / OwningConnectionId cleanup for the next processor tick.
	PendingConnectionRemovals.Add(ConnectionId);
}

bool UMassCharacterSubsystem::TryRegisterForIrisFilter(
	const AActor* Owner,
	UE::Net::FNetRefHandle OwnerRefHandle,
	UReplicationSystem* ReplicationSystem)
{
	check(ReplicationSystem);

	const UE::Net::FNetObjectFilterHandle CharacterFilterHandle = ReplicationSystem->GetFilterHandle(UMassCharacterGridFilter::Name);
	if (!ensure(CharacterFilterHandle != UE::Net::InvalidNetObjectFilterHandle))
	{
		return false;
	}

	const FName FilterProfile = GetDefault<UMassCharacterSettings>()->PawnGridFilterProfile;
	if (!ReplicationSystem->SetFilter(OwnerRefHandle, CharacterFilterHandle, FilterProfile))
	{
		UE_LOGF(LogMassCharacters, Warning, "TryRegisterForIrisFilter: Failed to set the Mass grid filter (%ls)", *GetNameSafe(Owner));
		return false;
	}

	// SetFilter re-adds the object with every bit cleared. Updates still queued for the previous
	// membership would otherwise land on the new one, outside what the processor believes it sent.
	PendingAlwaysReplicatedRefHandles.Remove(OwnerRefHandle);
	PendingPawnReplicationUpdateInfos.RemoveAll([OwnerRefHandle](const FPawnReplicationUpdateInfo& Info)
	{
		return Info.NetRefHandle == OwnerRefHandle;
	});
	return true;
}

void UMassCharacterSubsystem::HandlePendingInitialization()
{
	check(EntityManager);
	check(SpawnerSystem);
	check(SimulationSystem);
	check(SimulationSystem->IsDuringMassProcessing() == false);
	
	for (TPair<FMassEntityTemplateID, TArray<UMassCharacterComponent*>>& EntitiesPerTemplateID : PendingCharacterEntities)
	{
		const FMassEntityTemplateID EntityTemplateID = EntitiesPerTemplateID.Key;
		const TSharedRef<FMassEntityTemplate>* EntityTemplatePtr = SpawnerSystem->GetTemplateRegistryInstance().FindTemplateFromTemplateID(EntityTemplateID);
		TArray<UMassCharacterComponent*>& CharacterComponents = EntitiesPerTemplateID.Value;
		if (!ensureMsgf(EntityTemplatePtr
			, TEXT("character entities pending for template %s, which is no longer registered (dropped by a module unload?)")
			, *EntityTemplateID.ToString()))
		{
			// nothing can spawn these anymore; declining replicates that, so clients receiving the pawn afterwards do not hide its meshes
			// emptying the queue lets the cleanup below remove it
			for (UMassCharacterComponent* Component : CharacterComponents)
			{
				Component->DeclineMassEntity(this);
			}
			CharacterComponents.Reset();
			continue;
		}
		const FMassEntityTemplate& EntityTemplate = EntityTemplatePtr->Get();

		// Decided components move to the front so the index-parallel loops below stay aligned. Deferred
		// ones are carried over to a later phase.
		const int32 MaxWaitFrames = UE::MassCharacters::CVars::MaxEntityCreationWaitFrames;
		int32 ReadyCount = UE::MassCharacters::Private::StablePartitionReadyComponents(CharacterComponents,
			[MaxWaitFrames](const UMassCharacterComponent* Component)
			{
				return UE::MassCharacters::Private::IsDecidedOrTimedOut(Component, MaxWaitFrames);
			});

		// A declined component is dropped from the queue and only decided again if it registers again. A
		// deferral that timed out is created. ReadyCount is kept in sync with each removal so the deferred
		// tail never enters the spawn range below.
		for (int32 Index = ReadyCount - 1; Index >= 0; --Index)
		{
			UMassCharacterComponent* Component = CharacterComponents[Index];
			if (Component->GetEntityCreationDecision() == EMassEntityCreationDecision::Decline)
			{
				Component->DeclineMassEntity(this);
				CharacterComponents.RemoveAt(Index, 1, EAllowShrinking::No);
				--ReadyCount;
			}
		}

		const int32 NewEntityCount = ReadyCount;

		if (NewEntityCount <= 0)
		{
			// this case is perfectly fine, all agents registered and unregistered before we processed the queue
			continue;
		}
	
		TArray<FMassEntityHandle> Entities;
		{
			TSharedPtr<FMassEntityManager::FEntityCreationContext> CreationContext =
				SpawnerSystem->SpawnEntities(EntityTemplate, NewEntityCount, Entities);
			check(Entities.Num() == NewEntityCount);
			
			if (EntityTemplate.GetObjectFragmentInitializers().Num())
			{
				const TConstArrayView<FMassEntityTemplateData::FObjectFragmentInitializerFunction> ObjectFragmentInitializers = EntityTemplate.GetObjectFragmentInitializers();

				for (int32 CharacterIndex = 0; CharacterIndex < Entities.Num(); ++CharacterIndex)
				{
					FMassEntityView EntityView(EntityTemplate.GetArchetype(), Entities[CharacterIndex]);
				
					AActor* Owner = CharacterComponents[CharacterIndex]->GetOwner();
					check(Owner);
					for (const FMassEntityTemplateData::FObjectFragmentInitializerFunction& Initializer : ObjectFragmentInitializers)
					{
						Initializer(*Owner, EntityView, EMassTranslationDirection::ActorToMass);
					}
				}
			}
			
			// Initialize fragment data
			for (int32 AgentIndex = 0; AgentIndex < Entities.Num(); ++AgentIndex)
			{
				AActor* Owner = CharacterComponents[AgentIndex]->GetOwner();
				
				// Set the MassActorFragment for use by Server Animation Selection, will use the ActorFragment to get the actor for animation data
				FMassActorFragment* ActorFragmentDataPtr = EntityManager->GetFragmentDataPtr<FMassActorFragment>(Entities[AgentIndex]);
				if (ActorFragmentDataPtr)
				{
					ActorFragmentDataPtr->SetAndUpdateHandleMap(Entities[AgentIndex], Owner, /*bInIsOwnedByMass=*/false);
				}

				FMassCharacterInstancedVisualizationParameters* VisualizationParameters = EntityManager->GetConstSharedFragmentDataPtr<FMassCharacterInstancedVisualizationParameters>(Entities[AgentIndex]);
				FMassCharacterVisualizationFragment* VisualizationFragment = EntityManager->GetFragmentDataPtr<FMassCharacterVisualizationFragment>(Entities[AgentIndex]);
				
				// Replicates to clients, which build the entity's ISKM desc from it.
				if (VisualizationFragment && VisualizationParameters && VisualizationParameters->VisualizationLookupObject.IsValid())
				{
					VisualizationFragment->VisualizationData = VisualizationParameters->VisualizationLookupObject->GetVisualizationDataForActor(Owner);
				}
			}
		}
		
		// Call this outside the CreationContext to make sure NetID is properly set in the NetworkIDFragment before we read it
		for (int32 AgentIndex = 0; AgentIndex < Entities.Num(); ++AgentIndex)
		{
			CharacterComponents[AgentIndex]->SetEntityHandle(Entities[AgentIndex]);
		}

		// Drop the components whose entities were just created; the not-ready tail stays queued.
		CharacterComponents.RemoveAt(0, NewEntityCount, EAllowShrinking::No);
	}

	// Templates whose queue fully drained are removed so an empty entry does not linger.
	for (auto It = PendingCharacterEntities.CreateIterator(); It; ++It)
	{
		if (It.Value().IsEmpty())
		{
			It.RemoveCurrent();
		}
	}
}

void UMassCharacterSubsystem::SetPawnReplicatedToConnection(UE::Net::FNetRefHandle NetRefHandle, uint32 ConnectionId, bool bShouldReplicate)
{
	FPawnReplicationUpdateInfo& NewReplicationUpdateInfo = PendingPawnReplicationUpdateInfos.Emplace_GetRef();
	NewReplicationUpdateInfo.NetRefHandle = NetRefHandle;
	NewReplicationUpdateInfo.ConnectionId = ConnectionId;
	NewReplicationUpdateInfo.bShouldReplicate = bShouldReplicate;
}

void UMassCharacterSubsystem::SetPawnAlwaysReplicated(UE::Net::FNetRefHandle NetRefHandle)
{
	PendingAlwaysReplicatedRefHandles.Add(NetRefHandle);
}

const TSet<uint32>& UMassCharacterSubsystem::GetPendingConnectionRemovals() const
{
	return PendingConnectionRemovals;
}

void UMassCharacterSubsystem::ClearPendingConnectionRemovals()
{
	PendingConnectionRemovals.Reset();
}

bool UMassCharacterSubsystem::IsFullResetPending() const
{
	return bFullResetPending;
}

void UMassCharacterSubsystem::ClearFullResetPending()
{
	bFullResetPending = false;
}

// ---- UMassCharacterISKMDataAsset deprecated-property migration ----

void UMassCharacterISKMDataAsset::Serialize(FArchive& Ar)
{
	Super::Serialize(Ar);

	if (Ar.IsLoading() && SkinnedAsset_DEPRECATED && Meshes.IsEmpty())
	{
		FMassCharacterISKMMeshEntry& Entry = Meshes.AddDefaulted_GetRef();
		Entry.SkinnedAsset = SkinnedAsset_DEPRECATED;
		Entry.TransformProvider = TransformProvider_DEPRECATED;

		SkinnedAsset_DEPRECATED = nullptr;
		TransformProvider_DEPRECATED = nullptr;
	}
}

// ---- end migration ----

// Single source of truth for the entry to mesh desc mapping, shared by asset validation and the runtime
// build below so the two cannot drift.
static FMassSkinnedMeshInstanceVisualizationMeshDesc MakeMeshDescFromEntry(const FMassCharacterISKMMeshEntry& Entry)
{
	FMassSkinnedMeshInstanceVisualizationMeshDesc MeshDescription;
	MeshDescription.Asset = Entry.SkinnedAsset;
	MeshDescription.TransformProvider = Entry.TransformProvider;
	MeshDescription.bCastShadows = Entry.bCastShadows;
	MeshDescription.LocalTransform = Entry.LocalTransform;
	MeshDescription.MinimumAllowedLOD = Entry.MinimumAllowedLOD;
	MeshDescription.AttachSocketName = Entry.AttachSocketName;
	MeshDescription.AttachParentMeshIndex = Entry.AttachParentMeshIndex;
	MeshDescription.AttachChildBoneName = Entry.AttachChildBoneName;
	MeshDescription.MaterialOverrides = Entry.MaterialOverrides;

	return MeshDescription;
}

#if WITH_EDITOR
EDataValidationResult UMassCharacterISKMDataAsset::IsDataValid(FDataValidationContext& Context) const
{
	EDataValidationResult Result = Super::IsDataValid(Context);

	// Two entries resolve to the same instanced skinned mesh component when their descs match, so compare
	// descs built the way the runtime builds them rather than a hand-maintained field list. MinimumAllowedLOD
	// is equalised because it is the field being reported on.
	auto SharesComponentIdentity = [](const FMassCharacterISKMMeshEntry& A, const FMassCharacterISKMMeshEntry& B)
		{
			FMassSkinnedMeshInstanceVisualizationMeshDesc DescA = MakeMeshDescFromEntry(A);
			FMassSkinnedMeshInstanceVisualizationMeshDesc DescB = MakeMeshDescFromEntry(B);
			DescA.MinimumAllowedLOD = 0;
			DescB.MinimumAllowedLOD = 0;

			return DescA == DescB;
		};

	for (int32 Idx = 0; Idx < Meshes.Num(); ++Idx)
	{
		const FMassCharacterISKMMeshEntry& Entry = Meshes[Idx];

		if (Entry.SkinnedAsset == nullptr)
		{
			Context.AddError(FText::FromString(FString::Printf(TEXT("Meshes[%d]: SkinnedAsset is null."), Idx)));
			Result = EDataValidationResult::Invalid;
		}

		// ClampMin only constrains the details panel, so already-serialized or procedurally authored
		// values can still be negative. Inert at runtime and normalised out of the desc identity,
		// so this reports authoring intent rather than guarding behaviour. Needs no asset.
		if (Entry.MinimumAllowedLOD < 0)
		{
			Context.AddWarning(FText::FromString(FString::Printf(
				TEXT("Meshes[%d]: MinimumAllowedLOD %d is negative; use 0 to leave the component class default in place."),
				Idx, Entry.MinimumAllowedLOD)));
		}

		if (Entry.SkinnedAsset != nullptr)
		{
			if (Entry.MinimumAllowedLOD > 0)
			{
				// Editor source model count; a cook can strip below this. Runtime clamps regardless.
				const int32 LODNum = Entry.SkinnedAsset->GetLODNum();
				if (Entry.MinimumAllowedLOD >= LODNum)
				{
					Context.AddError(FText::FromString(FString::Printf(
						TEXT("Meshes[%d]: MinimumAllowedLOD %d is out of range; %ls has %d LOD(s), so the highest valid value is %d."),
						Idx, Entry.MinimumAllowedLOD, *GetNameSafe(Entry.SkinnedAsset), LODNum, FMath::Max(0, LODNum - 1))));
					Result = EDataValidationResult::Invalid;
				}

				const USkeletalMesh* SkeletalMesh = Cast<const USkeletalMesh>(Entry.SkinnedAsset);
				if (SkeletalMesh != nullptr && SkeletalMesh->IsNaniteEnabled())
				{
					Context.AddWarning(FText::FromString(FString::Printf(
						TEXT("Meshes[%d]: MinimumAllowedLOD %d does not change the render LOD of %ls, which is ")
						TEXT("Nanite-enabled and selects LOD per cluster, but it still gives this entry its own ")
						TEXT("instanced skinned mesh component. Set it to 0 unless that split is intended."),
						Idx, Entry.MinimumAllowedLOD, *GetNameSafe(Entry.SkinnedAsset))));
				}
			}

			// Runs whatever the value, including the default 0: what matters is that the pair differs, not
			// which side carries the floor. Compared as applied, so a pair differing only below 0 is not
			// reported as a split it does not cause.
			const int32 EntryAppliedLOD = FMath::Max(0, Entry.MinimumAllowedLOD);
			for (int32 OtherIdx = 0; OtherIdx < Idx; ++OtherIdx)
			{
				const FMassCharacterISKMMeshEntry& Other = Meshes[OtherIdx];
				const int32 OtherAppliedLOD = FMath::Max(0, Other.MinimumAllowedLOD);
				if (OtherAppliedLOD != EntryAppliedLOD && SharesComponentIdentity(Other, Entry))
				{
					Context.AddWarning(FText::FromString(FString::Printf(
						TEXT("Meshes[%d] and Meshes[%d] are identical apart from MinimumAllowedLOD (%d vs %d); ")
						TEXT("this forces a second instanced skinned mesh component and prevents the two from instancing together."),
						OtherIdx, Idx, OtherAppliedLOD, EntryAppliedLOD)));
				}
			}
		}

		if (Entry.AttachParentMeshIndex != INDEX_NONE)
		{
			if (!Meshes.IsValidIndex(Entry.AttachParentMeshIndex))
			{
				Context.AddError(FText::FromString(FString::Printf(TEXT("Meshes[%d]: AttachParentMeshIndex %d is out of range (Meshes has %d entries)."),
					Idx, Entry.AttachParentMeshIndex, Meshes.Num())));
				Result = EDataValidationResult::Invalid;
			}
			else if (Entry.AttachParentMeshIndex == Idx)
			{
				Context.AddError(FText::FromString(FString::Printf(TEXT("Meshes[%d]: AttachParentMeshIndex references itself."), Idx)));
				Result = EDataValidationResult::Invalid;
			}
			else
			{
				// Walk the parent chain to detect cycles (A->B->C->A)
				int32 Current = Entry.AttachParentMeshIndex;
				for (int32 Step = 0; Step < Meshes.Num(); ++Step)
				{
					if (Current == INDEX_NONE || !Meshes.IsValidIndex(Current))
					{
						break;
					}
					Current = Meshes[Current].AttachParentMeshIndex;
					if (Current == Idx)
					{
						Context.AddError(FText::FromString(FString::Printf(TEXT("Meshes[%d]: Circular attachment chain detected."), Idx)));
						Result = EDataValidationResult::Invalid;
						break;
					}
				}
			}

			if (Entry.AttachSocketName == NAME_None)
			{
				Context.AddError(FText::FromString(FString::Printf(TEXT("Meshes[%d]: AttachParentMeshIndex is set but AttachSocketName is None."), Idx)));
				Result = EDataValidationResult::Invalid;
			}
		}
		else if (Entry.AttachSocketName != NAME_None)
		{
			Context.AddWarning(FText::FromString(FString::Printf(
				TEXT("Meshes[%d]: AttachSocketName is set but AttachParentMeshIndex is unset, so this mesh never attaches ")
				TEXT("and renders at the entity root without its LocalTransform. Set a parent or clear AttachSocketName."), Idx)));
		}
	}

	return Result;
}
#endif // WITH_EDITOR

namespace UE::MassCharacters::Private
{
/** Why Entry fails with every body, or null when the body it combines with decides. */
static const ANSICHAR* FindSetOnlyAttachmentProblem(const FMassCharacterISKMAttachmentEntry& Entry)
{
	if (Entry.Mesh.SkinnedAsset == nullptr)
	{
		return "has no skinned asset";
	}
	if (Entry.Mesh.AttachParentMeshIndex != INDEX_NONE)
	{
		return "must leave AttachParentMeshIndex unset and name its parent with BaseParentEntryIndex";
	}
	if (Entry.Mesh.AttachSocketName == NAME_None)
	{
		return "has no AttachSocketName";
	}
	if (Entry.BaseParentEntryIndex < 0)
	{
		return "has a negative BaseParentEntryIndex";
	}
	return nullptr;
}

/** True when Entry attaches to a usable parent among BaseEntries. Otherwise logs the reason and returns false. */
static bool ValidateAttachmentEntry(const FMassCharacterISKMAttachmentEntry& Entry,
	const int32 EntryIndex,
	TConstArrayView<FMassSkinnedMeshInstanceVisualizationMeshDesc> BaseEntries,
	const UObject* KeyObject)
{
	if (const ANSICHAR* const Problem = FindSetOnlyAttachmentProblem(Entry))
	{
		UE_LOGF(LogMassCharacters, Error, "BindVisualization: attachment entry %d %s; %ls binds its body only.",
			EntryIndex, Problem, *GetNameSafe(KeyObject));
		return false;
	}

	if (!BaseEntries.IsValidIndex(Entry.BaseParentEntryIndex))
	{
		UE_LOGF(LogMassCharacters, Error, "BindVisualization: attachment entry %d BaseParentEntryIndex %d "
			"is out of range for %d entries; %ls binds its body only.",
			EntryIndex, Entry.BaseParentEntryIndex, BaseEntries.Num(), *GetNameSafe(KeyObject));
		return false;
	}

	// A name with no matching socket is looked up as a bone.
	const USkinnedAsset* const ParentAsset = BaseEntries[Entry.BaseParentEntryIndex].Asset;
	if (ParentAsset == nullptr)
	{
		return false;
	}
	const USkeletalMeshSocket* const ParentSocket = ParentAsset->GetPartial<FSkinnedAssetEngineFunctions>().FindSocket(Entry.Mesh.AttachSocketName);
	const FName ParentBoneName = ParentSocket ? ParentSocket->BoneName : Entry.Mesh.AttachSocketName;
	const int32 ParentBoneIndex = ParentAsset->GetRefSkeleton().FindBoneIndex(ParentBoneName);
	if (ParentBoneIndex == INDEX_NONE)
	{
		UE_LOGF(LogMassCharacters, Error, "BindVisualization: attachment entry %d socket or bone '%ls' "
			"not found on '%ls' (Meshes[%d]); %ls binds its body only.",
			EntryIndex, *Entry.Mesh.AttachSocketName.ToString(), *GetNameSafe(ParentAsset), Entry.BaseParentEntryIndex, *GetNameSafe(KeyObject));
		return false;
	}

	// Bone map storage uploads only the unified map, or each LOD0 section's bones, so an attachment to any other bone stays at the mesh origin.
	const FSkeletalMeshRenderData* const ParentRenderData = ParentAsset->GetResourceForRendering();
	const FBoneIndexType ParentBone = static_cast<FBoneIndexType>(ParentBoneIndex);
	bool bParentBoneUploaded = true;
	if (ParentRenderData != nullptr && ParentRenderData->HasUnifiedBoneMap())
	{
		bParentBoneUploaded = ParentRenderData->GetUnifiedBoneMap().Contains(ParentBone);
	}
	else if (ParentRenderData != nullptr && !ParentRenderData->LODRenderData.IsEmpty())
	{
		bParentBoneUploaded = ParentRenderData->LODRenderData[0].RenderSections.ContainsByPredicate(
			[ParentBone](const FSkelMeshRenderSection& Section) { return Section.BoneMap.Contains(ParentBone); });
	}
	if (!bParentBoneUploaded)
	{
		UE_LOGF(LogMassCharacters, Error, "BindVisualization: attachment entry %d attaches to '%ls' on '%ls', "
			"which has no skin weights, so the attached mesh cannot follow it; %ls binds its body only. Attach to a socket on a skinned bone.",
			EntryIndex, *ParentBoneName.ToString(), *GetNameSafe(ParentAsset), *GetNameSafe(KeyObject));
		return false;
	}

	const FName ChildBoneName = Entry.Mesh.AttachChildBoneName;
	if (ChildBoneName != NAME_None && Entry.Mesh.SkinnedAsset->GetRefSkeleton().FindBoneIndex(ChildBoneName) == INDEX_NONE)
	{
		UE_LOGF(LogMassCharacters, Error, "BindVisualization: attachment entry %d child bone '%ls' not found on '%ls'; "
			"%ls binds its body only.",
			EntryIndex, *ChildBoneName.ToString(), *GetNameSafe(Entry.Mesh.SkinnedAsset), *GetNameSafe(KeyObject));
		return false;
	}

	return true;
}

static bool AreAttachmentEntriesEqual(TConstArrayView<FMassCharacterISKMAttachmentEntry> First,
	TConstArrayView<FMassCharacterISKMAttachmentEntry> Second)
{
	if (First.Num() != Second.Num())
	{
		return false;
	}
	// Base parents sit outside the mesh desc, and comparing assets with them spares building descs for most pairs.
	for (int32 EntryIndex = 0; EntryIndex < First.Num(); ++EntryIndex)
	{
		if (First[EntryIndex].BaseParentEntryIndex != Second[EntryIndex].BaseParentEntryIndex
			|| First[EntryIndex].Mesh.SkinnedAsset != Second[EntryIndex].Mesh.SkinnedAsset)
		{
			return false;
		}
	}
	for (int32 EntryIndex = 0; EntryIndex < First.Num(); ++EntryIndex)
	{
		if (MakeMeshDescFromEntry(First[EntryIndex].Mesh) != MakeMeshDescFromEntry(Second[EntryIndex].Mesh))
		{
			return false;
		}
	}
	return true;
}
}

FMassCharacterAttachmentSetId UMassCharacterSubsystem::RegisterAttachmentSet(TConstArrayView<FMassCharacterISKMAttachmentEntry> Entries)
{
	check(IsInGameThread());

	if (Entries.IsEmpty())
	{
		return FMassCharacterAttachmentSetId();
	}

	for (int32 EntryIndex = 0; EntryIndex < Entries.Num(); ++EntryIndex)
	{
		if (const ANSICHAR* const Problem = UE::MassCharacters::Private::FindSetOnlyAttachmentProblem(Entries[EntryIndex]))
		{
			UE_LOGF(LogMassCharacters, Error, "RegisterAttachmentSet: attachment entry %d %s; the set is not registered.", EntryIndex, Problem);
			return FMassCharacterAttachmentSetId();
		}
	}

	// Equal meshes share one component, which holds one instance per entity.
	for (int32 EntryIndex = 1; EntryIndex < Entries.Num(); ++EntryIndex)
	{
		const FMassSkinnedMeshInstanceVisualizationMeshDesc MeshDesc = MakeMeshDescFromEntry(Entries[EntryIndex].Mesh);
		for (int32 EarlierIndex = 0; EarlierIndex < EntryIndex; ++EarlierIndex)
		{
			if (MakeMeshDescFromEntry(Entries[EarlierIndex].Mesh) == MeshDesc)
			{
				UE_LOGF(LogMassCharacters, Error, "RegisterAttachmentSet: attachment entries %d and %d are the same mesh, "
					"which an entity shows once; the set is not registered.", EarlierIndex, EntryIndex);
				return FMassCharacterAttachmentSetId();
			}
		}
	}

	int32 SetIndex = AttachmentSets.IndexOfByPredicate([Entries](const FMassCharacterRegisteredAttachmentSet& RegisteredSet)
	{
		return UE::MassCharacters::Private::AreAttachmentEntriesEqual(RegisteredSet.Entries, Entries);
	});
	if (SetIndex == INDEX_NONE)
	{
		SetIndex = AttachmentSets.Num();
		AttachmentSets.AddDefaulted_GetRef().Entries = TArray<FMassCharacterISKMAttachmentEntry>(Entries);
	}
	return SetIdFromIndex(SetIndex);
}

const FMassCharacterRegisteredAttachmentSet* UMassCharacterSubsystem::FindAttachmentSet(const FMassCharacterAttachmentSetId SetId) const
{
	const int32 SetIndex = IndexFromSetId(SetId);
	return AttachmentSets.IsValidIndex(SetIndex) ? &AttachmentSets[SetIndex] : nullptr;
}

FMassCharacterAttachmentSetId UMassCharacterSubsystem::SetIdFromIndex(const int32 SetIndex)
{
	check(SetIndex >= 0);
	return FMassCharacterAttachmentSetId(static_cast<uint32>(SetIndex) + 1);
}

int32 UMassCharacterSubsystem::IndexFromSetId(const FMassCharacterAttachmentSetId SetId)
{
	const uint32 MaxIdValue = static_cast<uint32>(MAX_int32);
	return (SetId.IsValid() && SetId.GetValue() <= MaxIdValue) ? static_cast<int32>(SetId.GetValue() - 1) : INDEX_NONE;
}

void UMassCharacterSubsystem::MakeAttachmentSetDesc(TConstArrayView<FMassCharacterISKMAttachmentEntry> Entries,
	FSkinnedMeshInstanceVisualizationDesc& OutDesc)
{
	OutDesc = FSkinnedMeshInstanceVisualizationDesc();
	for (const FMassCharacterISKMAttachmentEntry& Entry : Entries)
	{
		OutDesc.Meshes.Add(MakeMeshDescFromEntry(Entry.Mesh));
	}
}

FSkinnedMeshInstanceVisualizationDescHandle UMassCharacterSubsystem::FindOrAddDescHandleForDataAsset(const UMassCharacterISKMDataAsset* DataAsset)
{
	UMassVisualizationComponent* const CurrentComponent = GetVisualizationComponent();
	if (DataAsset == nullptr || CurrentComponent == nullptr)
	{
		return FSkinnedMeshInstanceVisualizationDescHandle();
	}
	SyncDescCacheWithVisualizationComponent(*CurrentComponent);
	const TObjectKey<UMassCharacterISKMDataAsset> Key(DataAsset);
	if (const FSkinnedMeshInstanceVisualizationDescHandle* CachedHandle = BodyDescHandles.Find(Key))
	{
		return *CachedHandle;
	}

	FSkinnedMeshInstanceVisualizationDesc MeshDesc;
	if (!MakeSkinnedMeshVisualizationDescFromDataAsset(DataAsset, MeshDesc) || !MeshDesc.IsValid())
	{
		// An invalid handle is cached so each asset reports its failure once.
		BodyDescHandles.Add(Key, FSkinnedMeshInstanceVisualizationDescHandle());
		return FSkinnedMeshInstanceVisualizationDescHandle();
	}

	// Invalid only while the visualization component is missing, so the asset stays uncached.
	const FSkinnedMeshInstanceVisualizationDescHandle Handle = FindOrAddSkinnedMeshVisualizationDesc(MeshDesc);
	if (Handle.IsValid())
	{
		// Pinned so another owner removing an equal desc leaves the cached handle valid.
		PinSkinnedMeshVisualizationDesc(Handle);
		BodyDescHandles.Add(Key, Handle);
		BoundKeys.Add(DataAsset);
	}
	return Handle;
}

FSkinnedMeshInstanceVisualizationDescHandle UMassCharacterSubsystem::FindOrAddAttachmentDescHandle(const FMassCharacterAttachmentSetId SetId)
{
	if (const FSkinnedMeshInstanceVisualizationDescHandle* CachedHandle = AttachmentDescHandles.Find(SetId))
	{
		return *CachedHandle;
	}

	const FMassCharacterRegisteredAttachmentSet* const AttachmentSet = FindAttachmentSet(SetId);
	if (AttachmentSet == nullptr)
	{
		return FSkinnedMeshInstanceVisualizationDescHandle();
	}

	FSkinnedMeshInstanceVisualizationDesc MeshDesc;
	MakeAttachmentSetDesc(AttachmentSet->Entries, MeshDesc);
	const FSkinnedMeshInstanceVisualizationDescHandle Handle = FindOrAddSkinnedMeshVisualizationDesc(MeshDesc);
	if (Handle.IsValid())
	{
		PinSkinnedMeshVisualizationDesc(Handle);
		AttachmentDescHandles.Add(SetId, Handle);
	}
	return Handle;
}

bool UMassCharacterSubsystem::IsDescBuilt(const FSkinnedMeshInstanceVisualizationDescHandle Handle)
{
	FMassInstancedSkinnedMeshInfoArrayView MeshInfos = GetMutableInstancedSkinnedMeshInfos();
	return MeshInfos.IsValidIndex(Handle.ToIndex()) && MeshInfos[Handle.ToIndex()].IsValid();
}

bool UMassCharacterSubsystem::IsAttachmentSetUsableOnBody(const FSkinnedMeshInstanceVisualizationDescHandle BodyHandle, const FMassCharacterAttachmentSetId SetId, const UObject* KeyObject)
{
	const FMassCharacterRegisteredAttachmentSet* const AttachmentSet = FindAttachmentSet(SetId);
	if (AttachmentSet == nullptr)
	{
		bool bAlreadyLogged = false;
		LoggedUnregisteredSetIds.Add(SetId, &bAlreadyLogged);
		UE_CLOGF(!bAlreadyLogged, LogMassCharacters, Warning, "Attachment set %u is not registered with this world; %ls binds its body only.",
			SetId.GetValue(), *GetNameSafe(KeyObject));
		return false;
	}

	const FDescKey Key(BodyHandle, SetId);
	if (const bool* const bCachedUsable = AttachmentSetUsableOnBody.Find(Key))
	{
		return *bCachedUsable;
	}

	bool bUsable = true;
	FMassInstancedSkinnedMeshInfoArrayView MeshInfos = GetMutableInstancedSkinnedMeshInfos();
	if (!MeshInfos.IsValidIndex(BodyHandle.ToIndex()))
	{
		return false;
	}
	const TConstArrayView<FMassSkinnedMeshInstanceVisualizationMeshDesc> BaseEntries = MeshInfos[BodyHandle.ToIndex()].GetDesc().Meshes;
	for (int32 EntryIndex = 0; EntryIndex < AttachmentSet->Entries.Num() && bUsable; ++EntryIndex)
	{
		bUsable = UE::MassCharacters::Private::ValidateAttachmentEntry(AttachmentSet->Entries[EntryIndex], EntryIndex, BaseEntries, KeyObject);
	}
	AttachmentSetUsableOnBody.Add(Key, bUsable);
	return bUsable;
}

void UMassCharacterSubsystem::SyncDescCacheWithVisualizationComponent(const UMassVisualizationComponent& CurrentComponent)
{
	const uint32 ClearAllCount = CurrentComponent.GetClearAllCount();
	if (DescCacheComponent.Get() == &CurrentComponent && DescCacheClearAllCount == ClearAllCount)
	{
		return;
	}

	// Handles index the component's desc slots, which a clear frees and a new component reuses.
	bRebindAllPending = bRebindAllPending || !BodyDescHandles.IsEmpty() || !DescHandlesByKeyObject.IsEmpty() || !AttachmentDescHandles.IsEmpty();
	DescHandlesByKeyObject.Reset();
	AttachmentSetUsableOnBody.Reset();
	BodyDescHandles.Reset();
	AttachmentDescHandles.Reset();
	DescCacheComponent = &CurrentComponent;
	DescCacheClearAllCount = ClearAllCount;
}

bool UMassCharacterSubsystem::AreDescCachesCurrent() const
{
	const UMassVisualizationComponent* CurrentComponent = GetVisualizationComponent();
	return CurrentComponent != nullptr && DescCacheComponent.Get() == CurrentComponent
		&& DescCacheClearAllCount == CurrentComponent->GetClearAllCount();
}

bool UMassCharacterSubsystem::IsDescForVisualizationObject(const FSkinnedMeshInstanceVisualizationDescHandle Handle, const UObject* VisObject) const
{
	return AreDescCachesCurrent() && DescHandlesByKeyObject.FindPair(TObjectKey<UObject>(VisObject), Handle) != nullptr;
}

FSkinnedMeshInstanceVisualizationDescHandle UMassCharacterSubsystem::ResolveVisualizationDesc(
	const UObject* VisObject, const FMassEntityHandle Entity, EMassCharacterVisualizationStatus& OutStatus)
{
	OutStatus = EMassCharacterVisualizationStatus::Failed;
	UMassVisualizationComponent* CurrentComponent = GetVisualizationComponent();
	if (CurrentComponent == nullptr)
	{
		return FSkinnedMeshInstanceVisualizationDescHandle();
	}
	SyncDescCacheWithVisualizationComponent(*CurrentComponent);

	const UMassCharacterVisualizationHandler* Handler = nullptr;
	if (VisObject != nullptr && EntityManager->IsEntityActive(Entity))
	{
		const FMassEntityView EntityView(*EntityManager, Entity);
		Handler = EntityView.GetConstSharedFragmentData<FMassCharacterInstancedVisualizationParameters>().VisualizationLookupObject.Get();
	}
	if (Handler != nullptr)
	{
		const FSkinnedMeshInstanceVisualizationDescHandle Handle = Handler->ResolveVisualizationDesc(GetWorld(), VisObject, OutStatus);
		if (OutStatus == EMassCharacterVisualizationStatus::Pending)
		{
			return FSkinnedMeshInstanceVisualizationDescHandle();
		}
		if (OutStatus == EMassCharacterVisualizationStatus::Resolved && Handle.IsValid())
		{
			const TObjectKey<UObject> Key(VisObject);
			if (!DescHandlesByKeyObject.FindPair(Key, Handle))
			{
				PinSkinnedMeshVisualizationDesc(Handle);
				DescHandlesByKeyObject.Add(Key, Handle);
				BoundKeys.Add(VisObject);
			}
			return Handle;
		}
	}
	OutStatus = EMassCharacterVisualizationStatus::Failed;
	bool bAlreadyLogged = false;
	LoggedInvalidVisualizationObjects.Add(TObjectKey<UObject>(VisObject), &bAlreadyLogged);
	UE_CLOGF(!bAlreadyLogged, LogMassCharacters, Warning,
		"Client entity %d could not resolve visualization object '%ls' through visualization handler '%ls'; it keeps its current visualization.",
		Entity.Index, *GetNameSafe(VisObject), *GetNameSafe(Handler));
	return FSkinnedMeshInstanceVisualizationDescHandle();
}

UE::MassCharacters::EBindResult UMassCharacterSubsystem::BindVisualization(
	const FMassEntityHandle Entity,
	FMassCharacterVisualizationFragment& Visualization,
	FMassRepresentationFragment& Representation,
	const FMassNetworkIDFragment* const NetID)
{
	check(IsInGameThread());

	// The instance processor clears both handles while local visualization is disabled, so a bind would be lost.
	if (NetID != nullptr && IsLocalVisualizationDisabledForEntity(NetID->NetID))
	{
		return UE::MassCharacters::EBindResult::Skipped;
	}

	// Descs register on the visualization component, so a bind without one would build descs it cannot keep.
	UMassVisualizationComponent* const CurrentComponent = GetVisualizationComponent();
	if (CurrentComponent == nullptr)
	{
		return UE::MassCharacters::EBindResult::Skipped;
	}
	SyncDescCacheWithVisualizationComponent(*CurrentComponent);

	if (IsBoundToCurrentVisualization(Visualization))
	{
		return Visualization.bBoundToBodyFallback ? UE::MassCharacters::EBindResult::FellBackToBody : UE::MassCharacters::EBindResult::AlreadyBound;
	}

	const UObject* KeyObject = Visualization.VisualizationData.GetKeyData();
	// A null key retains the last body, including when its attachments change or the component clears.
	if (KeyObject == nullptr && (!HasLiveDesc(Visualization) || Visualization.AttachmentSetId != Visualization.BoundSetId))
	{
		KeyObject = Visualization.BoundKey;
	}
	if (KeyObject == nullptr)
	{
		return UE::MassCharacters::EBindResult::Skipped;
	}

	EMassCharacterVisualizationStatus BodyStatus;
	FSkinnedMeshInstanceVisualizationDescHandle BodyHandle = ResolveVisualizationDesc(KeyObject, Entity, BodyStatus);
	if (BodyStatus == EMassCharacterVisualizationStatus::Pending)
	{
		return UE::MassCharacters::EBindResult::BodyPending;
	}
	if (!BodyHandle.IsValid() && Visualization.BoundKey != nullptr && Visualization.BoundKey != KeyObject
		&& (!HasLiveDesc(Visualization) || Visualization.AttachmentSetId != Visualization.BoundSetId))
	{
		KeyObject = Visualization.BoundKey;
		BodyHandle = ResolveVisualizationDesc(KeyObject, Entity, BodyStatus);
		if (BodyStatus == EMassCharacterVisualizationStatus::Pending)
		{
			return UE::MassCharacters::EBindResult::BodyPending;
		}
	}
	if (!BodyHandle.IsValid())
	{
		return UE::MassCharacters::EBindResult::Skipped;
	}

	const FMassCharacterAttachmentSetId SetId = Visualization.AttachmentSetId;
	FSkinnedMeshInstanceVisualizationDescHandle AttachmentHandle;
	if (SetId.IsValid() && IsAttachmentSetUsableOnBody(BodyHandle, SetId, KeyObject))
	{
		AttachmentHandle = FindOrAddAttachmentDescHandle(SetId);
	}

	// Attaching needs both descs' components, so the entity keeps its current visualization until they exist.
	// Without a live desc it has none to keep, so the body binds now and the set on a later bind.
	if (AttachmentHandle.IsValid() && (!IsDescBuilt(BodyHandle) || !IsDescBuilt(AttachmentHandle)))
	{
		if (!HasLiveDesc(Visualization))
		{
			Representation.SkinnedMeshDescHandle = BodyHandle;
			Visualization.VisualizationHandle = BodyHandle;
			Visualization.AttachmentHandle = FSkinnedMeshInstanceVisualizationDescHandle();
			Visualization.BoundKey = KeyObject;
			Visualization.BoundSetId = FMassCharacterAttachmentSetId();
			Visualization.bBoundToBodyFallback = false;
		}
		return UE::MassCharacters::EBindResult::AttachmentPending;
	}

	// Handles from a cleared or replaced component name nothing, and their attachment records went with it.
	const bool bHadLiveDesc = HasLiveDesc(Visualization);
	if (bHadLiveDesc && Visualization.AttachmentHandle.IsValid() && Visualization.AttachmentHandle != AttachmentHandle)
	{
		CurrentComponent->ClearEntityAttachment(Entity, Visualization.AttachmentHandle);
	}

	// An unregistered set, or one whose desc cannot attach yet, records no set so the next bind tries again.
	const FMassCharacterRegisteredAttachmentSet* const AttachmentSet = FindAttachmentSet(SetId);
	FMassCharacterAttachmentSetId BoundSetId = AttachmentSet != nullptr ? SetId : FMassCharacterAttachmentSetId();
	if (AttachmentHandle.IsValid())
	{
		check(AttachmentSet != nullptr);
		TArray<int32, TInlineAllocator<32>> ParentMeshIndices;
		for (const FMassCharacterISKMAttachmentEntry& Entry : AttachmentSet->Entries)
		{
			ParentMeshIndices.Add(Entry.BaseParentEntryIndex);
		}
		if (!CurrentComponent->SetEntityAttachment(Entity, AttachmentHandle, BodyHandle, ParentMeshIndices))
		{
			AttachmentHandle = FSkinnedMeshInstanceVisualizationDescHandle();
			BoundSetId = FMassCharacterAttachmentSetId();
		}
	}

	const bool bFellBackToBody = SetId.IsValid() && !AttachmentHandle.IsValid();
	const bool bWasBound = bHadLiveDesc && Visualization.VisualizationHandle == BodyHandle && Visualization.AttachmentHandle == AttachmentHandle;

	Representation.SkinnedMeshDescHandle = BodyHandle;
	Visualization.VisualizationHandle = BodyHandle;
	Visualization.AttachmentHandle = AttachmentHandle;
	Visualization.BoundKey = KeyObject;
	Visualization.BoundSetId = BoundSetId;
	Visualization.bBoundToBodyFallback = bFellBackToBody;

	if (bFellBackToBody)
	{
		return UE::MassCharacters::EBindResult::FellBackToBody;
	}
	return bWasBound ? UE::MassCharacters::EBindResult::AlreadyBound : UE::MassCharacters::EBindResult::Bound;
}

bool UMassCharacterSubsystem::MakeSkinnedMeshVisualizationDescFromDataAsset(const UMassCharacterISKMDataAsset* InDataAsset, FSkinnedMeshInstanceVisualizationDesc& OutDesc)
{
	OutDesc = FSkinnedMeshInstanceVisualizationDesc();

	if (!IsValid(InDataAsset))
	{
		UE_LOGF(LogMassCharacters, Warning, "MakeSkinnedMeshVisualizationDescFromDataAsset: Invalid data asset provided");
		return false;
	}

	const TArray<FMassCharacterISKMMeshEntry>& MeshEntries = InDataAsset->GetMeshEntries();
	if (MeshEntries.IsEmpty())
	{
		UE_LOGF(LogMassCharacters, Warning, "MakeSkinnedMeshVisualizationDescFromDataAsset: No mesh entries in %ls", *GetNameSafe(InDataAsset));
		return false;
	}

	// AttachParentMeshIndex values reference positions in the MeshEntries array. Skipping
	// invalid entries would compact the output and corrupt those indices. Basic validation
	// here (null, range, self-ref); full cycle detection is done by IsDataValid at save time.
	for (int32 Idx = 0; Idx < MeshEntries.Num(); ++Idx)
	{
		const FMassCharacterISKMMeshEntry& Entry = MeshEntries[Idx];

		if (Entry.SkinnedAsset == nullptr)
		{
			UE_LOGF(LogMassCharacters, Error, "MakeSkinnedMeshVisualizationDescFromDataAsset: Null SkinnedAsset at Meshes[%d] in %ls, rejecting asset",
				Idx, *GetNameSafe(InDataAsset));
			return false;
		}

		if (Entry.AttachParentMeshIndex != INDEX_NONE)
		{
			if (!MeshEntries.IsValidIndex(Entry.AttachParentMeshIndex))
			{
				UE_LOGF(LogMassCharacters, Error, "MakeSkinnedMeshVisualizationDescFromDataAsset: Meshes[%d] AttachParentMeshIndex %d is out of range in %ls, rejecting asset",
					Idx, Entry.AttachParentMeshIndex, *GetNameSafe(InDataAsset));
				return false;
			}
			if (Entry.AttachParentMeshIndex == Idx)
			{
				UE_LOGF(LogMassCharacters, Error, "MakeSkinnedMeshVisualizationDescFromDataAsset: Meshes[%d] AttachParentMeshIndex references itself in %ls, rejecting asset",
					Idx, *GetNameSafe(InDataAsset));
				return false;
			}
		}
	}

	for (const FMassCharacterISKMMeshEntry& Entry : MeshEntries)
	{
		OutDesc.Meshes.Add(MakeMeshDescFromEntry(Entry));
	}

	OutDesc.TransformOffset = InDataAsset->GetLocalVisualizationTransform();
	OutDesc.bUseTransformOffset = true;

	return true;
}

void UMassCharacterSubsystem::SetClientConfig(APlayerController* PC, FName CVarPrefix, const FMassCharacterClientConfig& Config)
{
	if (PC == nullptr)
	{
		return;
	}

	FMassCharacterClientConfigBindings Bindings;
	if (!FMassCharacterCVarRegistry::TryGetBindings(CVarPrefix, Bindings))
	{
		// No bindings registered for this prefix means a malicious or stale client. Drop the entry.
		UE_LOGF(LogMassCharacters, Warning, "SetClientConfig from %ls: prefix '%ls' is not registered; dropping payload.",
			*GetNameSafe(PC), *CVarPrefix.ToString());
		return;
	}

	FMassCharacterClientConfig Clamped = Config;
	FMassCharacterCVarRegistry::ClampToBindings(CVarPrefix, Clamped);

	const TWeakObjectPtr<APlayerController> Key(PC);

	// Opportunistic prune of GC'd PC entries. Runs on the write path (cvar-change frequency) instead
	// of every tick so the cost amortizes against actual writes rather than the processor cadence.
	for (auto It = ClientConfigs.CreateIterator(); It; ++It)
	{
		if (!It.Key().IsValid())
		{
			It.RemoveCurrent();
		}
	}
	for (auto It = PendingReplicationInit.CreateIterator(); It; ++It)
	{
		if (!It.Key().IsValid())
		{
			It.RemoveCurrent();
		}
	}

	// OFF->ON edge on bOptedIn arms the pending-replication-init flush.
	bool bPreviousOptedIn = false;
	if (TMap<FName, FMassCharacterClientConfig>* InnerMap = ClientConfigs.Find(Key))
	{
		if (FMassCharacterClientConfig* ExistingPrefixConfig = InnerMap->Find(CVarPrefix))
		{
			bPreviousOptedIn = ExistingPrefixConfig->bOptedIn;
		}
	}

	if (!bPreviousOptedIn && Clamped.bOptedIn)
	{
		PendingReplicationInit.FindOrAdd(Key).Add(CVarPrefix);
	}

	ClientConfigs.FindOrAdd(Key).FindOrAdd(CVarPrefix) = Clamped;
}

bool UMassCharacterSubsystem::TryGetClientConfig(const APlayerController* PC, FName CVarPrefix, FMassCharacterClientConfig& OutConfig) const
{
	if (PC == nullptr)
	{
		return false;
	}
	const TWeakObjectPtr<APlayerController> Key(const_cast<APlayerController*>(PC));
	const TMap<FName, FMassCharacterClientConfig>* InnerMap = ClientConfigs.Find(Key);
	if (InnerMap == nullptr)
	{
		return false;
	}
	const FMassCharacterClientConfig* Found = InnerMap->Find(CVarPrefix);
	if (Found == nullptr)
	{
		return false;
	}
	OutConfig = *Found;
	return true;
}

bool UMassCharacterSubsystem::ConsumePendingReplicationInit(APlayerController* PC, FName CVarPrefix)
{
	if (PC == nullptr)
	{
		return false;
	}
	const TWeakObjectPtr<APlayerController> Key(PC);
	TSet<FName>* Prefixes = PendingReplicationInit.Find(Key);
	if (Prefixes == nullptr)
	{
		return false;
	}
	const bool bWasPending = Prefixes->Remove(CVarPrefix) > 0;
	if (Prefixes->IsEmpty())
	{
		PendingReplicationInit.Remove(Key);
	}
	return bWasPending;
}


