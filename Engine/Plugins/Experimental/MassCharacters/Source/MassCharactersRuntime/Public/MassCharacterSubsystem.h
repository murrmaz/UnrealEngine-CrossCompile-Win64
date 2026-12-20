// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/ArrayView.h"
#include "Containers/Map.h"
#include "Containers/Set.h"
#include "CoreMinimal.h"
#include "InstanceDataTypes.h"
#include "InstancedStaticMeshDelegates.h"
#include "Delegates/IDelegateInstance.h"
#include "Iris/ReplicationSystem/NetRefHandle.h"
#include "Mass/Requirements.h"
#include "Net/Core/Connection/ConnectionHandle.h"
#include "MassCharacterClientConfig.h"
#include "MassCharacterAttachmentTypes.h"
#include "MassCharacterComponent.h"
#include "MassCharacterFragments.h"
#include "MassCharacterTypes.h"
#include "MassSubsystemBase.h"
#include "MassRepresentationSubsystem.h"
#include "Templates/TypeHash.h"
#include "UObject/ObjectKey.h"
#include "UObject/WeakObjectPtr.h"
#include "UObject/WeakObjectPtrTemplates.h"
#include "MassSystem.h"
#include "MassCharacterSubsystem.generated.h"

#define UE_API MASSCHARACTERSRUNTIME_API

class APlayerController;
class UReplicationSystem;
class UMassSpawnerSubsystem;
class UMassSimulationSubsystem;
class ACharacter;
class UMassCharacterPawnReplicationFilterProcessor;
class UMassNetGenericProxy;
class UMassEntityConfigAsset;
class UMassVisualizationComponent;
struct FMassCharacterVisualizationFragment;
struct FMassNetworkIDFragment;
struct FMassRepresentationFragment;

/**
 *
 */
UCLASS(MinimalAPI)
class UMassCharacterSubsystem : public UMassRepresentationSubsystem
{
	GENERATED_BODY()

public:
	FMassEntityTemplateID RegisterCharacterComponent(UMassCharacterComponent* CharacterComponent);
	void UnregisterCharacterComponent(UMassCharacterComponent* CharacterComponent);

	void NotifyCharacterComponentReplicated(UMassCharacterComponent* CharacterComponent);
	void NotifyCharacterComponentDestroyed(const UMassCharacterComponent* CharacterComponent);
	bool IsPawnLocallySpawnedForEntity(FMassNetworkID EntityNetID) const;
	bool IsPawnVisualizationReadyForEntity(FMassNetworkID EntityNetID) const;
	void SetPawnVisualizationEnabledForEntity(FMassNetworkID EntityNetID, bool bVisible);
	bool IsPawnVisualizationEnabledForEntity(FMassNetworkID EntityNetID) const;
	ACharacter* GetPawnForEntity(FMassNetworkID EntityNetID) const;

	// Combined single-lookup version: checks readiness, sets mesh visibility, and returns the spawned pawn.
	// Returns true and sets OutPawn if visualization is ready; returns false (OutPawn = nullptr) otherwise.
	// Prefer this over calling IsPawnVisualizationReadyForEntity + SetPawnVisualizationEnabledForEntity + GetPawnForEntity separately.
	bool UpdatePawnVisualizationStatus(FMassNetworkID EntityNetID, ACharacter*& OutPawn);

	// Client-side suppression of the Mass entity's local visualization (ISM/ISKM instance).
	// Set true when game code is providing its own visual for the underlying pawn (e.g. a local
	// ragdoll on death) and the Mass instance would otherwise double up. The visualization processor
	// honors this on its next tick, tearing down any existing skinned-mesh instance.
	// Passing false is for teardown only. A live entity renders nothing again until a reference update or BindVisualization binds it.
	UE_API void SetLocalVisualizationDisabledForEntity(FMassNetworkID EntityNetID, bool bDisabled);
	UE_API bool IsLocalVisualizationDisabledForEntity(FMassNetworkID EntityNetID) const;

	FTransform GetSpawnedPawnTransformForEntity(FMassNetworkID EntityNetID) const;

	void SetPawnReplicatedToConnection(UE::Net::FNetRefHandle NetRefHandle, uint32 ConnectionId, bool bShouldReplicate);

	struct FPawnReplicationUpdateInfo
	{
		UE::Net::FNetRefHandle NetRefHandle;
		uint32 ConnectionId;
		bool bShouldReplicate;
	};
	const TArray<FPawnReplicationUpdateInfo>& GetPendingPawnReplicationUpdateInfos();
	void ClearPendingPawnReplicationUpdateInfos();

	/** Replicates NetRefHandle to every connection on the Mass grid filter, subject only to distance
	 *  culling. For an owner left on the filter with no entity. */
	void SetPawnAlwaysReplicated(UE::Net::FNetRefHandle NetRefHandle);
	const TArray<UE::Net::FNetRefHandle>& GetPendingAlwaysReplicatedRefHandles() const;
	void ClearPendingAlwaysReplicatedRefHandles();

	/** Puts OwnerRefHandle on the Mass grid filter with UMassCharacterSettings::PawnGridFilterProfile.
	 *  Joining again after a leave re-adds the object, so clients lose it until the new entity's first
	 *  pawn replication pass. */
	bool TryRegisterForIrisFilter(const AActor* Owner, UE::Net::FNetRefHandle OwnerRefHandle, UReplicationSystem* ReplicationSystem);

	UE_API bool MakeSkinnedMeshVisualizationDescFromDataAsset(const UMassCharacterISKMDataAsset* InDataAsset, FSkinnedMeshInstanceVisualizationDesc& OutDesc);

	/** Resolves the key through the entity's handler and pins completed descriptions for the world's life. */
	FSkinnedMeshInstanceVisualizationDescHandle ResolveVisualizationDesc(const UObject* VisObject, FMassEntityHandle Entity, EMassCharacterVisualizationStatus& OutStatus);

	/** True when a handler resolved VisObject to a handle on the current visualization component. */
	UE_API bool IsDescForVisualizationObject(FSkinnedMeshInstanceVisualizationDescHandle Handle, const UObject* VisObject) const;

	/** Builds and caches the body description used by the default visualization handler. */
	UE_API FSkinnedMeshInstanceVisualizationDescHandle FindOrAddDescHandleForDataAsset(const UMassCharacterISKMDataAsset* DataAsset);

	/** Replaces OutDesc with one mesh per entry, kept apart from any body. Each mesh attaches to an entity's body through
	 *  UMassVisualizationComponent::SetEntityAttachment. */
	static UE_API void MakeAttachmentSetDesc(TConstArrayView<FMassCharacterISKMAttachmentEntry> Entries,
		FSkinnedMeshInstanceVisualizationDesc& OutDesc);

	/** Game thread. Registers meshes to attach to client bodies for the life of the world. Equal entries share an id, and the set's desc builds on
	 *  first bind. Returns no set for empty entries, or with an error for an entry every body would reject. */
	UE_API FMassCharacterAttachmentSetId RegisterAttachmentSet(TConstArrayView<FMassCharacterISKMAttachmentEntry> Entries);

	/** Client, game thread. Binds the key's body desc and, when it suits, the set's desc, writing the caller's fragments before returning.
	 *  Callers declare UMassRepresentationSubsystem ReadWrite, since a bind can register descs, which stay registered for the world's life. */
	UE_API UE::MassCharacters::EBindResult BindVisualization(FMassEntityHandle Entity,
		FMassCharacterVisualizationFragment& Visualization,
		FMassRepresentationFragment& Representation,
		const FMassNetworkIDFragment* NetID);

	/** True when BindVisualization bound Visualization's handles for its current key and set. */
	bool IsBoundToCurrentVisualization(const FMassCharacterVisualizationFragment& Visualization) const;

	/** Server-side. Clamps Config against the per-trait ranges and replaces the (PC, prefix) entry.
	 *  bOptedIn OFF->ON transitions are recorded for ConsumePendingReplicationInit. */
	UE_API void SetClientConfig(APlayerController* PC, FName CVarPrefix, const FMassCharacterClientConfig& Config);

	/** False signals "use trait fallback values, treat bOptedIn as false". */
	UE_API bool TryGetClientConfig(const APlayerController* PC, FName CVarPrefix, FMassCharacterClientConfig& OutConfig) const;

	/** Returns true exactly once per OFF->ON bOptedIn transition for (PC, prefix). */
	UE_API bool ConsumePendingReplicationInit(APlayerController* PC, FName CVarPrefix);

protected:

	// USubsystem BEGIN
	UE_API virtual void Initialize(FSubsystemCollectionBase& Collection) override;
	UE_API virtual void PostInitialize() override;
	UE_API virtual void OnWorldBeginPlay(UWorld& InWorld) override;
	UE_API virtual void Deinitialize() override;
	// USubsystem END

	virtual bool ShouldSpawnVisualizerOnInitialize() const override
	{
		return true;
	}

	void OnProcessingPhaseStarted(const float DeltaSeconds, const EMassProcessingPhase Phase);

private:
	// The replication filter processor consumes ConnectionId-keyed cleanup state queued here.
	friend class UMassCharacterPawnReplicationFilterProcessor;
	// Runs the rebind sweep after a component clear.
	friend class UMassCharacterVisInitProcessor;

	struct FDescKey
	{
		FDescKey(const FSkinnedMeshInstanceVisualizationDescHandle InBodyHandle, const FMassCharacterAttachmentSetId InSetId)
			: BodyHandle(InBodyHandle)
			, SetId(InSetId)
		{
		}

		bool operator==(const FDescKey& Other) const
		{
			return BodyHandle == Other.BodyHandle && SetId == Other.SetId;
		}

		friend uint32 GetTypeHash(const FDescKey& Key)
		{
			return HashCombineFast(GetTypeHash(Key.BodyHandle.ToIndex()), GetTypeHash(Key.SetId));
		}

		FSkinnedMeshInstanceVisualizationDescHandle BodyHandle;
		FMassCharacterAttachmentSetId SetId;
	};

	/** Called every PrePhysics tick. Resubscribes and full-resets on RepSystem create/destroy/recreate. */
	void SyncReplicationSystemSubscription();
	/** Cleans up subscription state when the current ReplicationSystem is being abandoned (destroyed, swapped, or torn down). */
	void UnsubscribeFromReplicationSystem();
	/** Subscribes to a freshly-discovered ReplicationSystem so we receive connection-removed events. */
	void SubscribeToReplicationSystem(UReplicationSystem* RepSystem);
	/** Handler invoked by Iris when a parent connection is removed. Strips queued replication updates
	 *  synchronously and queues per-entity cleanup for the next processor tick. */
	void HandleIrisConnectionRemoved(UE::Net::FConnectionHandle ConnectionHandle);

	/** Connection IDs that need per-entity PawnSpawnTime / OwningConnectionId cleanup on the next processor tick. */
	const TSet<uint32>& GetPendingConnectionRemovals() const;
	void ClearPendingConnectionRemovals();

	/** True when the ReplicationSystem was destroyed/recreated since the last processor tick. */
	bool IsFullResetPending() const;
	void ClearFullResetPending();

	TMap<FMassEntityTemplateID, TArray<UMassCharacterComponent*>> PendingCharacterEntities;
	
	TSharedPtr<FMassEntityManager> EntityManager;
	
	UPROPERTY(Transient)
	TObjectPtr<UMassSpawnerSubsystem> SpawnerSystem;

	UPROPERTY(Transient)
	TObjectPtr<UMassSimulationSubsystem> SimulationSystem;

	TMap<FMassNetworkID, TWeakObjectPtr<UMassCharacterComponent>> ReplicatedPawns;

	// Client-side NetIDs whose Mass visualization is currently suppressed by game code. The flag
	// outlives the owning character component (the pawn can be locally destroyed before the Mass
	// entity is); entries are cleared by UMassCharacterVisualizationInstanceRemover when the
	// underlying Mass entity is finally destroyed.
	TSet<FMassNetworkID> LocallyDisabledVisualizations;

	void HandlePendingInitialization();

	/** Copies the server entity's FMassNetworkIDFragment NetID onto the allocated proxy, which
	 *  MassIrisReplication then carries to the client in the creation header. */
	void HandleServerProxyAllocated(FMassEntityHandle EntityHandle, UMassNetGenericProxy* Proxy);

	/** Writes the proxy's replicated NetID into the client entity's FMassNetworkIDFragment so the
	 *  client pawn/entity correlation keyed on FMassNetworkID (ReplicatedPawns) resolves. */
	void HandleClientProxyAttached(UMassNetGenericProxy* Proxy);

	/** Tags a character entity for UMassCharacterVisInitProcessor when its proxy's object references change and it is
	 *  unbound or bound to a different key. */
	void RequestVisualizationInit(UMassNetGenericProxy* Proxy);

	/** SetId's desc, built and registered on first use. Invalid for no set, and for an unregistered id, which warns once and stays
	 *  uncached so a later registration binds. */
	FSkinnedMeshInstanceVisualizationDescHandle FindOrAddAttachmentDescHandle(FMassCharacterAttachmentSetId SetId);

	/** True when Handle's desc has its components and LOD ranges. */
	bool IsDescBuilt(FSkinnedMeshInstanceVisualizationDescHandle Handle);

	/** True when every entry of SetId finds its parent socket or bone on the resolved body. Each failing pair logs once. */
	bool IsAttachmentSetUsableOnBody(FSkinnedMeshInstanceVisualizationDescHandle BodyHandle, FMassCharacterAttachmentSetId SetId, const UObject* KeyObject);

	/** Empties the desc caches when the visualization component was replaced or cleared since the cache was filled, and marks every
	 *  bound entity for UMassCharacterVisInitProcessor to rebind. */
	void SyncDescCacheWithVisualizationComponent(const UMassVisualizationComponent& CurrentComponent);

	bool IsRebindAllPending() const
	{
		return bRebindAllPending;
	}

	void ClearRebindAllPending()
	{
		bRebindAllPending = false;
	}

	/** True when the entity's desc is valid and was registered since the visualization component was last cleared or replaced. */
	bool HasLiveDesc(const FMassCharacterVisualizationFragment& Visualization) const;

	/** Null for no set, or for an id beyond the sets this world registered. */
	const FMassCharacterRegisteredAttachmentSet* FindAttachmentSet(FMassCharacterAttachmentSetId SetId) const;

	static FMassCharacterAttachmentSetId SetIdFromIndex(int32 SetIndex);

	/** INDEX_NONE for no set. */
	static int32 IndexFromSetId(FMassCharacterAttachmentSetId SetId);

	bool AreDescCachesCurrent() const;

	// Handle for our subscription to UMassNetServerSubsystem::OnServerProxyAllocated.
	FDelegateHandle ServerProxyAllocatedHandle;
	// Handle for our subscription to UMassNetClientSubsystem::OnClientProxyAttached.
	FDelegateHandle ClientProxyAttachedHandle;
	FDelegateHandle ClientProxyObjectRefsAppliedHandle;

	// The component the cached handles were registered on, and its clear count at the time.
	TWeakObjectPtr<const UMassVisualizationComponent> DescCacheComponent;
	uint32 DescCacheClearAllCount = 0;
	bool bRebindAllPending = false;

	// Built from UMassCharacterVisInitProcessor::AddBindingRequirements, so only entities the processor binds get tagged.
	FMassFragmentRequirements VisInitBindingRequirements;

	// Many entities share a few data assets and sets, so each builds and registers its desc once. Lives as long as the world,
	// so an edit to a data asset applies from the next world.
	TMap<TObjectKey<UMassCharacterISKMDataAsset>, FSkinnedMeshInstanceVisualizationDescHandle> BodyDescHandles;
	TMap<FMassCharacterAttachmentSetId, FSkinnedMeshInstanceVisualizationDescHandle> AttachmentDescHandles;
	TMap<FDescKey, bool> AttachmentSetUsableOnBody;

	// Handlers may resolve the same key to different layouts. Each completed pair owns a pin.
	TMultiMap<TObjectKey<UObject>, FSkinnedMeshInstanceVisualizationDescHandle> DescHandlesByKeyObject;

	// Retains the last body key so a null replicated key can recover after a component clear.
	UPROPERTY(Transient)
	TSet<TObjectPtr<const UObject>> BoundKeys;

	// Registered templates reference their handlers weakly.
	UPROPERTY(Transient)
	TArray<TObjectPtr<UMassEntityConfigAsset>> RegisteredEntityConfigs;

	// Unregistered set ids already warned about.
	TSet<FMassCharacterAttachmentSetId> LoggedUnregisteredSetIds;

	// Holds every registered set, so their assets stay referenced for the world's life. Indexed through IndexFromSetId.
	UPROPERTY(Transient)
	TArray<FMassCharacterRegisteredAttachmentSet> AttachmentSets;

	// Visualization keys of the wrong class, so each one warns once.
	TSet<TObjectKey<UObject>> LoggedInvalidVisualizationObjects;

	TArray<FPawnReplicationUpdateInfo> PendingPawnReplicationUpdateInfos;

	// See SetPawnAlwaysReplicated. Kept separate from PendingPawnReplicationUpdateInfos: entries here
	// have no ConnectionId, and HandleIrisConnectionRemoved's per-ConnectionId cleanup of that array
	// does not apply to them.
	TArray<UE::Net::FNetRefHandle> PendingAlwaysReplicatedRefHandles;

	// Iris connection IDs that need per-entity PawnSpawnTime / OwningConnectionId cleanup on the next processor tick.
	TSet<uint32> PendingConnectionRemovals;

	// Handle for our subscription to UReplicationSystem::OnConnectionRemoved.
	FDelegateHandle ConnectionRemovedHandle;

	// The ReplicationSystem we subscribed to. Used to detect destroy/recreate (e.g. RestartIrisSystem,
	// TryUpgradeNetworkFeatures, hotfix flows) so we can resubscribe and trigger a full state reset.
	TWeakObjectPtr<UReplicationSystem> SubscribedReplicationSystem;

	// Set when the ReplicationSystem was destroyed/recreated. Processor consumes this on next tick.
	bool bFullResetPending = false;

	// Outer key PC, inner key cvar prefix. Per-prefix RPCs merge into the inner map without
	// disturbing other prefixes.
	TMap<TWeakObjectPtr<APlayerController>, TMap<FName, FMassCharacterClientConfig>> ClientConfigs;

	// One-shot flags for OFF->ON bOptedIn transitions; the filter processor consumes them to flush
	// bypass-mode state on the first opted-in tick.
	TMap<TWeakObjectPtr<APlayerController>, TSet<FName>> PendingReplicationInit;
};

USTRUCT()
struct FMassSystem_MassCharacterSubsystem : public FMassSystem
{
	GENERATED_BODY()
};

UE_DECLARE_MASS_SUBSYSTEM_WRAPPER(UMassCharacterSubsystem, FMassSystem_MassCharacterSubsystem, /*GameThreadOnly=*/true, /*ThreadSafeWrite=*/false);

inline bool UMassCharacterSubsystem::HasLiveDesc(const FMassCharacterVisualizationFragment& Visualization) const
{
	return Visualization.VisualizationHandle.IsValid() && !bRebindAllPending;
}

inline bool UMassCharacterSubsystem::IsBoundToCurrentVisualization(const FMassCharacterVisualizationFragment& Visualization) const
{
	const UObject* const Key = Visualization.VisualizationData.GetKeyData();
	return Visualization.VisualizationHandle.IsValid()
		&& Visualization.BoundSetId == Visualization.AttachmentSetId
		&& Key != nullptr
		&& HasLiveDesc(Visualization)
		&& Visualization.BoundKey == Key;
}

#undef UE_API
