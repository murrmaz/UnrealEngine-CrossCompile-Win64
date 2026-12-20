// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Delegates/IDelegateInstance.h"
#include "GameFramework/Actor.h"
#include "Misc/MTAccessDetector.h"
#include "MassRepresentationTypes.h"
#include "MassSkinnedMeshRepresentationTypes.h"
#include "MassActorSpawnerSubsystem.h"
#include "MassSubsystemBase.h"
#include "Mass/ExternalSubsystemTraits.h"
#include "MassSystem.h"
#include "Templates/Function.h"
#include "UObject/ObjectKey.h"
#include "MassRepresentationSubsystem.generated.h"

class UMassVisualizationComponent;
class AMassVisualizer;
class UMaterialInterface;
class UStaticMesh;
struct FStaticMeshInstanceVisualizationDesc;
struct FMassInstancedStaticMeshInfo;
struct FMassActorSpawnRequestHandle;
class UMassActorSpawnerSubsystem;
class UMassAgentComponent;
struct FMassEntityManager;
enum class EMassProcessingPhase : uint8;
class UWorldPartitionSubsystem;

/**
 * Subsystem responsible for all visual of mass agents, will handle actors spawning and static mesh instances
 */
UCLASS(MinimalAPI)
class UMassRepresentationSubsystem : public UMassSubsystemBase
{
	GENERATED_BODY()

public:
	/** 
	 * Get the index of the static mesh visual type, will add a new one if does not exist  
	 * @param Desc is the information for the static mesh that will be instantiated later via AddStaticMeshInstance()
	 * @return The index of the static mesh type 
	 */
	MASSREPRESENTATION_API FStaticMeshInstanceVisualizationDescHandle FindOrAddStaticMeshDesc(const FStaticMeshInstanceVisualizationDesc& Desc);

	/** Returns whether Desc is valid for this subsystem's latched visualization backend. */
	MASSREPRESENTATION_API bool IsStaticMeshDescValid(const FStaticMeshInstanceVisualizationDesc& Desc) const;

	/**
	 * Creates a dedicated visual type described by host Desc and ties ISMComponent to it.
	 * @note this is a helper function for a common "single ISMComponent" case. Calls AddVisualDescWithISMComponents under the hood.
	 * @return The index of the visual type
	 */
	MASSREPRESENTATION_API FStaticMeshInstanceVisualizationDescHandle AddVisualDescWithISMComponent(const FStaticMeshInstanceVisualizationDesc& Desc, UInstancedStaticMeshComponent& ISMComponent);

	/**
	 * Creates a dedicated visual type described by host Desc and ties given ISMComponents to it.
	 * @return The index of the visual type
	 */
	MASSREPRESENTATION_API FStaticMeshInstanceVisualizationDescHandle AddVisualDescWithISMComponents(const FStaticMeshInstanceVisualizationDesc& Desc, TArrayView<TObjectPtr<UInstancedStaticMeshComponent>> ISMComponents);

	/**
	 * Fetches FMassISMCSharedData indicated by DescriptionIndex, or nullptr if it's not a valid index
	 */
	MASSREPRESENTATION_API const FMassISMCSharedData* GetISMCSharedDataForDescriptionIndex(const int32 DescriptionIndex) const;

	/**
	 * Fetches FMassISMCSharedData indicated by an ISMC, or nullptr if the ISMC is not represented by any shared data.
	 */
	MASSREPRESENTATION_API const FMassISMCSharedData* GetISMCSharedDataForInstancedStaticMesh(const UInstancedStaticMeshComponent* ISMC) const;

	/** Returns whether this subsystem latched the MassEngine dynamic ISM backend on initialization. */
	bool UsesMassEngineISM() const
	{
		return bUseMassEngineISM;
	}

	/**
	 * Visits each in-game visible static-mesh visual managed by this subsystem across ISMC and MassEngine dynamic ISM backends.
	 * Invokes Callback with the mesh and live instance count, including 0-instance renderers.
	 * Holds UE_MT_SCOPED_READ_ACCESS on InstancedStaticMeshInfosDetector (checked where ENABLE_MT_DETECTOR is enabled)
	 * and iterates ISMCSharedData by index, so Callback must not call mutating visual-desc APIs on this subsystem.
	 */
	MASSREPRESENTATION_API void ForEachVisibleStaticMeshVisual(TFunctionRef<void(const UStaticMesh&, int32)> Callback) const;

	/** 
	 * Removes all data associated with a given VisualizationIndex. Note that this is safe to do only if there are no
	 * entities relying on this index. No entity data patching will take place.
	 */
	MASSREPRESENTATION_API void RemoveVisualDesc(const FStaticMeshInstanceVisualizationDescHandle VisualizationHandle);

	/** 
	 * @return the array of all the static mesh instance component information
	 */
	MASSREPRESENTATION_API FMassInstancedStaticMeshInfoArrayView GetMutableInstancedStaticMeshInfos();

	/** Mark render state of the static mesh instances dirty */
	MASSREPRESENTATION_API void DirtyStaticMeshInstances();

	/** Prepares batched static-mesh and skinned-mesh visualization updates for the current frame. */
	MASSREPRESENTATION_API void BeginVisualChanges();

	/** Applies batched static-mesh and skinned-mesh visualization updates for the current frame. */
	MASSREPRESENTATION_API void EndVisualChanges();

	/** 
	 * Store the template actor uniquely and return an index to it 
	 * @param ActorClass is a template actor class we will need to spawn for an agent 
	 * @return The index of the template actor type
	 */
	MASSREPRESENTATION_API int16 FindOrAddTemplateActor(const TSubclassOf<AActor>& ActorClass);

	/** 
	 * Get or spawn an actor from the TemplateActorIndex
	 * @param MassAgent is the handle to the associated mass agent
	 * @param Transform where to create this actor
	 * @param TemplateActorIndex is the index of the type fetched with FindOrAddTemplateActor()
	 * @param SpawnRequestHandle [IN/OUT] IN: previously requested spawn OUT: newly requested spawn
	 * @param Priority of this spawn request in comparison with the others, lower value means higher priority (optional)
	 * @param ActorPreSpawnDelegate is an optional delegate called before the spawning of an actor
	 * @param ActorPostSpawnDelegate is an optional delegate called once the actor is spawned
	 * @return The spawned actor from the template actor type if ready
	 */
	MASSREPRESENTATION_API AActor* GetOrRequestSpawnActorFromTemplate(const FMassEntityHandle MassAgent, const FTransform& Transform, const int16 TemplateActorIndex, FMassActorSpawnRequestHandle& InOutSpawnRequestHandle, float Priority = MAX_FLT,
		FMassActorPreSpawnDelegate ActorPreSpawnDelegate = FMassActorPreSpawnDelegate(), FMassActorPostSpawnDelegate ActorPostSpawnDelegate = FMassActorPostSpawnDelegate());

	/**
	 * Cancel spawning request that is matching the TemplateActorIndex
	 * @param MassAgent is the handle to the associated mass agent
	 * @param TemplateActorIndex is the template type of the actor to release in case it was successfully spawned
	 * @param SpawnRequestHandle [IN/OUT] previously requested spawn, gets invalidated as a result of this call.
	 * @return True if spawning request was canceled
	 */
	MASSREPRESENTATION_API bool CancelSpawning(const FMassEntityHandle MassAgent, const int16 TemplateActorIndex, FMassActorSpawnRequestHandle & SpawnRequestHandle);

	/**
	 * Release an actor that is matching the TemplateActorIndex
	 * @param MassAgent is the handle to the associated mass agent
	 * @param TemplateActorIndex is the template type of the actor to release in case it was successfully spawned
	 * @param ActorToRelease is the actual actor to release if any
	 * @param bImmediate means it needs to be done immediately and not queue for later
	 * @return True if actor was released
	 */
	MASSREPRESENTATION_API bool ReleaseTemplateActor(const FMassEntityHandle MassAgent, const int16 TemplateActorIndex, AActor* ActorToRelease, bool bImmediate);

	/**
	 * Release an actor or cancel its spawning if it is matching the TemplateActorIndex
	 * @param MassAgent is the handle to the associated mass agent
	 * @param TemplateActorIndex is the template type of the actor to release in case it was successfully spawned
	 * @param ActorToRelease is the actual actor to release if any
	 * @param SpawnRequestHandle [IN/OUT] previously requested spawn, gets invalidated as a result of this call.
	 * @param bImmediate whether to perform the actor destruction immediately, otherwise it will be queued for processing later
	 * @return True if actor was released or spawning request was canceled
	 */
	MASSREPRESENTATION_API bool ReleaseTemplateActorOrCancelSpawning(const FMassEntityHandle MassAgent, const int16 TemplateActorIndex, AActor* ActorToRelease, FMassActorSpawnRequestHandle& SpawnRequestHandle, bool bImmediate = false);


	/**
	 * Compare if an actor matches the registered template actor
	 * @param Actor to compare its class against the template
	 * @param TemplateActorIndex is the template type of the actor to compare against
	 * @return True if actor matches the template
	 */
	MASSREPRESENTATION_API bool DoesActorMatchTemplate(const AActor& Actor, const int16 TemplateActorIndex) const;

	MASSREPRESENTATION_API TSubclassOf<AActor> GetTemplateActorClass(const int16 TemplateActorIndex);

	MASSREPRESENTATION_API bool IsCollisionLoaded(const FName TargetGrid, const FTransform& Transform) const;

	/**
	 * Responds to the FMassEntityTemplate getting destroyed, and releases reference to corresponding Actor in TemplateActors
	 */
	MASSREPRESENTATION_API void ReleaseTemplate(const TSubclassOf<AActor>& ActorClass);

	/**
	 * Release all references to static meshes and template actors
	 * Use with caution, all entities using this representation subsystem must be destroy otherwise they will point to invalid resources */
	MASSREPRESENTATION_API void ReleaseAllResources();

	UMassActorSpawnerSubsystem* GetActorSpawnerSubsystem() const 
	{ 
		return ActorSpawnerSubsystem;
	}

	PRAGMA_DISABLE_DEPRECATION_WARNINGS
	/** Access to the visualization component for animation state readback */
	UMassVisualizationComponent* GetVisualizationComponent() const
	{
		return VisualizationComponent.Get();
	}
	PRAGMA_ENABLE_DEPRECATION_WARNINGS

protected:
	// USubsystem BEGIN
	MASSREPRESENTATION_API virtual void Initialize(FSubsystemCollectionBase& Collection) override;
	MASSREPRESENTATION_API virtual void Deinitialize() override;
	// USubsystem END

	/** Override to return true when a subsystem requires AMassVisualizer to exist immediately on Initialize. */
	virtual bool ShouldSpawnVisualizerOnInitialize() const
	{
		return false;
	}

	MASSREPRESENTATION_API bool SpawnVisualizer(TNotNull<UWorld*> World);

	/** Needed for batching the update of static mesh transform */
	MASSREPRESENTATION_API void OnProcessingPhaseStarted(float DeltaSeconds, EMassProcessingPhase Phase);

	/** Process all removed IDs in FMassISMCSharedData and apply to the ISM component. */
	MASSREPRESENTATION_API void ProcessRemoves(UInstancedStaticMeshComponent& ISMComponent, FMassISMCSharedData& SharedData, bool bUpdateNavigation = true);

	/** Applies changes accumulated in SharedData while manually updating the Instance ID mapping. */
	MASSREPRESENTATION_API void HandleChangesWithExternalIDTracking(UInstancedStaticMeshComponent& ISMComponent, FMassISMCSharedData& SharedData);

	/** Applies accumulated add/remove deltas on a MassEngine DynamicManagedGroup entity without a UInstancedStaticMeshComponent. */
	MASSREPRESENTATION_API bool HandleMassEngineChangesWithExternalIDTracking(FMassEntityManager& EntityManager, FMassISMCSharedData& SharedData);

	/** Constructs pending static-mesh backends for registered descriptors. */
	MASSREPRESENTATION_API void ConstructStaticMeshComponents();

	/**
	 * Creates LODSignificance ranges for all the meshes indicated by Info.
	 * @param StaticMeshRefKeys if not empty, used when adding individual mesh entries to LOD significance ranges.
	 */
	MASSREPRESENTATION_API void BuildLODSignificanceForInfo(FMassInstancedStaticMeshInfo& Info
		, TConstArrayView<FISMCSharedDataKey> StaticMeshRefKeys);

	/** Either adds an element to InstancedStaticMeshInfos or reuses a freed slot from InstancedStaticMeshInfosFreeIndices. */
	MASSREPRESENTATION_API FStaticMeshInstanceVisualizationDescHandle AddInstancedStaticMeshInfo(const FStaticMeshInstanceVisualizationDesc& Desc);

	MASSREPRESENTATION_API void OnMassAgentComponentEntityAssociated(const UMassAgentComponent& AgentComponent);
	MASSREPRESENTATION_API void OnMassAgentComponentEntityDetaching(const UMassAgentComponent& AgentComponent);

	MASSREPRESENTATION_API bool ReleaseTemplateActorInternal(const int16 TemplateActorIndex, AActor* ActorToRelease, bool bImmediate);
	MASSREPRESENTATION_API bool CancelSpawningInternal(const int16 TemplateActorIndex, FMassActorSpawnRequestHandle& SpawnRequestHandle, bool bImmediateActorRelease = false);

	/** Drops one HandledMassAgents reference for MassAgent after an actor or spawn request got released on its behalf. */
	void DecrementHandledMassAgent(const FMassEntityHandle MassAgent);

	static MASSREPRESENTATION_API void AddReferencedObjects(UObject* InThis, FReferenceCollector& Collector);

public:

	/**
	 * @return the array of all the skinned mesh instance component information
	 */
	MASSREPRESENTATION_API FMassInstancedSkinnedMeshInfoArrayView GetMutableInstancedSkinnedMeshInfos();

	/** 
	 * Get the index of the skinned mesh visual type, will add a new one if does not exist
	 * @param Desc is the information for the mesh that will be instantiated later when adding a skinned mesh instance
	 * @return The index of the mesh type
	 */
	MASSREPRESENTATION_API FSkinnedMeshInstanceVisualizationDescHandle FindOrAddSkinnedMeshVisualizationDesc(const FSkinnedMeshInstanceVisualizationDesc& Desc);

	/**
	 * Removes the bookkeeping associated with a given skinned mesh VisualizationHandle. Safe only when no entities rely on this
	 * handle, since no entity data patching takes place. A pinned desc is removed by its last unpin. A component's shared data
	 * and map entry stay while another desc references it, and components themselves stay registered.
	 */
	MASSREPRESENTATION_API void RemoveSkinnedMeshVisualizationDesc(const FSkinnedMeshInstanceVisualizationDescHandle VisualizationHandle);

	/** Keeps VisualizationHandle's desc alive through RemoveSkinnedMeshVisualizationDesc, for code that caches the handle. */
	MASSREPRESENTATION_API void PinSkinnedMeshVisualizationDesc(const FSkinnedMeshInstanceVisualizationDescHandle VisualizationHandle);

	/** Releases one pin. The last unpin of a desc removed while pinned removes it. */
	MASSREPRESENTATION_API void UnpinSkinnedMeshVisualizationDesc(const FSkinnedMeshInstanceVisualizationDescHandle VisualizationHandle);

protected:

	struct FTemplateActorData
	{
		TSubclassOf<AActor> Actor;
		uint32 RefCount{0u};
	};
	
	struct FTemplateActorEqualsPredicate
	{
		const TSubclassOf<AActor>& ActorClass;

		FTemplateActorEqualsPredicate(const TSubclassOf<AActor>& ActorClass) : ActorClass(ActorClass) {}

		bool operator()(const FTemplateActorData& ActorData) const
		{
			return ActorData.Actor == ActorClass;
		}
	};

	PRAGMA_DISABLE_DEPRECATION_WARNINGS
	AMassVisualizer* GetVisualizer() const
	{
		return Visualizer.Get();
	}
	PRAGMA_ENABLE_DEPRECATION_WARNINGS

	/** The array of all the template actors */
	TSparseArray<FTemplateActorData> TemplateActors;
	UE_MT_DECLARE_RW_ACCESS_DETECTOR(TemplateActorsMTAccessDetector);

	/** Weak references allow GC of the visualizer actor and its level during GFP unload / map transitions. */
	UE_DEPRECATED(5.8, "Direct access to VisualizationComponent is deprecated. Use GetVisualizationComponent() instead.")
	UPROPERTY(Transient)
	TWeakObjectPtr<UMassVisualizationComponent> VisualizationComponent;

	UE_DEPRECATED(5.8, "Direct access to Visualizer is deprecated. Use GetVisualizer() instead.")
	UPROPERTY(Transient)
	TWeakObjectPtr<AMassVisualizer> Visualizer;

	UPROPERTY(Transient)
	TObjectPtr<UMassActorSpawnerSubsystem> ActorSpawnerSubsystem;

	TSharedPtr<FMassEntityManager> EntityManager;

	UPROPERTY(Transient)
	TObjectPtr<UWorldPartitionSubsystem> WorldPartitionSubsystem;

	/** The distance a failed spawned actor needs to move before we retry */
	float RetryMovedDistanceSq = 1000000.0f;

	/** The time to wait before retrying a to spawn actor that failed */
	float RetryTimeInterval = 10.0f;

	/** Keeping track of all the mass agent this subsystem is responsible for spawning actors */
	TMap<FMassEntityHandle, int32> HandledMassAgents;

	/** The information of all the instanced static meshes. Use AddInstancedStaticMeshInfo to add elements. */
	UPROPERTY(Transient)
	TArray<FMassInstancedStaticMeshInfo> InstancedStaticMeshInfos;
	UE_MT_DECLARE_RW_ACCESS_DETECTOR(InstancedStaticMeshInfosDetector);

	/** Indices into InstancedStaticMeshInfos that have been released and can be reused. */
	TArray<FStaticMeshInstanceVisualizationDescHandle> InstancedStaticMeshInfosFreeIndices;

	/** Mapping from ISMComponent or MassEngine group key to corresponding VisualDescHandle. */
	TMap<FISMCSharedDataKey, FStaticMeshInstanceVisualizationDescHandle> ISMComponentMap;

	FMassISMCSharedDataMap ISMCSharedData;

	/** Handles in InstancedStaticMeshInfos whose static-mesh backend entries still need construction. */
	TArray<FStaticMeshInstanceVisualizationDescHandle> InstancedSMComponentsRequiringConstructing;

	//-----------------------------------------------------------------------------
	// DEPRECATED
	//-----------------------------------------------------------------------------
public:
	UE_DEPRECATED(5.8, "Use GetOrRequestSpawnActorFromTemplate instead.")
	AActor* GetOrSpawnActorFromTemplate(const FMassEntityHandle MassAgent, const FTransform& Transform, const int16 TemplateActorIndex, FMassActorSpawnRequestHandle& InOutSpawnRequestHandle, float Priority = MAX_FLT,
		FMassActorPreSpawnDelegate ActorPreSpawnDelegate = FMassActorPreSpawnDelegate(), FMassActorPostSpawnDelegate ActorPostSpawnDelegate = FMassActorPostSpawnDelegate())
	{
		return GetOrRequestSpawnActorFromTemplate(MassAgent, Transform, TemplateActorIndex, InOutSpawnRequestHandle, Priority, MoveTemp(ActorPreSpawnDelegate), MoveTemp(ActorPostSpawnDelegate));
	}

private:
	/**
	 * Collision-free key for MeshDescToISMCMap matching all backend-relevant mesh fields
	 * while ignoring LOD ranges so meshes share renderers across LODs.
	 */
	struct FMeshDescBackendKey
	{
		TObjectKey<UStaticMesh> Mesh;
		TArray<TObjectKey<UMaterialInterface>> MaterialOverrides;
		TObjectKey<UClass> ISMComponentClass;
		FTransform LocalTransform = FTransform::Identity;
		TEnumAsByte<EComponentMobility::Type> Mobility = EComponentMobility::Movable;
		bool bCastShadows = false;
		bool bRequiresExternalInstanceIDTracking = false;

		FMeshDescBackendKey() = default;
		FMeshDescBackendKey(const FMassStaticMeshInstanceVisualizationMeshDesc& MeshDesc, bool bUseMassEngine);

		bool operator==(const FMeshDescBackendKey& Other) const
		{
			return Mesh == Other.Mesh
				&& MaterialOverrides == Other.MaterialOverrides
				&& ISMComponentClass == Other.ISMComponentClass
				&& bCastShadows == Other.bCastShadows
				&& bRequiresExternalInstanceIDTracking == Other.bRequiresExternalInstanceIDTracking
				&& Mobility == Other.Mobility
				&& LocalTransform.GetTranslation() == Other.LocalTransform.GetTranslation()
				&& LocalTransform.GetScale3D() == Other.LocalTransform.GetScale3D()
				&& LocalTransform.GetRotation() == Other.LocalTransform.GetRotation();
		}

		friend uint32 GetTypeHash(const FMeshDescBackendKey& Key)
		{
			uint32 Hash = GetTypeHash(Key.Mesh);
			Hash = HashCombine(GetTypeHash(Key.bCastShadows), Hash);
			Hash = HashCombine(GetTypeHash(Key.bRequiresExternalInstanceIDTracking), Hash);
			Hash = HashCombine(GetTypeHash(Key.Mobility.GetValue()), Hash);
			Hash = HashCombine(GetTypeHash(Key.LocalTransform), Hash);
			Hash = HashCombine(GetTypeHash(Key.ISMComponentClass), Hash);
			for (const TObjectKey<UMaterialInterface>& MaterialOverride : Key.MaterialOverrides)
			{
				Hash = HashCombine(GetTypeHash(MaterialOverride), Hash);
			}
			return Hash;
		}
	};

	FMassEntityManager* GetLiveMassEntityManager() const;
	void ClearAllStaticMeshVisualInstances();
	void ScrubVisualizerOwnedStaticMeshComponents(FObjectKey VisualizerActorKey
		, TArray<TWeakObjectPtr<UInstancedStaticMeshComponent>>& OutOwnedISMCsToDestroy);
	void OnWorldCleanup(UWorld* World, bool bSessionEnded, bool bCleanupResources);

	UFUNCTION()
	MASSREPRESENTATION_API void HandleVisualizerEndPlay(AActor* Actor, EEndPlayReason::Type EndPlayReason);

	UFUNCTION()
	MASSREPRESENTATION_API void HandleVisualizerDestroyed(AActor* Actor);

	/**
	 * Mapping FMeshDescBackendKey to FMassISMCSharedData entries for all FMassStaticMeshInstanceVisualizationMeshDesc
	 * that did not come with an external ISMC explicitly provided.
	 * Used only for initialization.
	 * Entries added via AddVisualDescWithISMComponents never enter this map.
	 */
	TMap<FMeshDescBackendKey, FISMCSharedDataKey> MeshDescToISMCMap;

	FDelegateHandle OnWorldCleanupHandle;

	/** Latched value of mass.representation.UseMassEngineISM captured at subsystem initialization. */
	bool bUseMassEngineISM = false;

	bool bStaticMeshVisualsClearedForTeardown = false;

	/** Used for default return value from GetMutableInstancedSkinnedMeshInfos. */
	UE_MT_DECLARE_RW_ACCESS_DETECTOR(InstancedSkinnedMeshInfosDetector);
};

USTRUCT()
struct FMassSystem_MassRepresentationSubsystem : public FMassSystem
{
	GENERATED_BODY()
};

UE_DECLARE_MASS_SUBSYSTEM_WRAPPER(UMassRepresentationSubsystem, FMassSystem_MassRepresentationSubsystem, /*GameThreadOnly=*/true, /*ThreadSafeWrite=*/false);
