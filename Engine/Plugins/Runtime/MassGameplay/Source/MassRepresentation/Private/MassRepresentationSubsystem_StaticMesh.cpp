// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "MassRepresentationSubsystem.h"
#include "Components/HierarchicalInstancedStaticMeshComponent.h"
#include "Components/InstancedStaticMeshComponent.h"
#include "CoreGlobals.h"
#include "Engine/CollisionProfile.h"
#include "Engine/StaticMesh.h"
#include "Engine/World.h"
#include "HAL/IConsoleManager.h"
#include "Mass/EntityManager.h"
#include "MassEntitySubsystem.h"
#include "MassRepresentationTypes.h"
#include "MassVisualizationComponent.h"
#include "MassVisualizer.h"
#include "Mesh/MassEngineDynamicISMGroupUtils.h"
#include "Mesh/MassEngineISMGroupUtils.h"
#include "VisualLogger/VisualLogger.h"

DECLARE_CYCLE_STAT(TEXT("Mass Representation EndVisualChanges"), STAT_Mass_RepresentationSubsystem_EndVisualChanges, STATGROUP_Mass);
DECLARE_CYCLE_STAT(TEXT("Mass Visualization HandleIDs"), STAT_Mass_VisualizationComponent_HandleChangesWithExternalIDTracking, STATGROUP_Mass);

DEFINE_STAT(STAT_Mass_VisualizationComponent_InstancesRemovedNum);
DEFINE_STAT(STAT_Mass_VisualizationComponent_InstancesAddedNum);

namespace UE::Mass::Representation
{
	int32 GCallUpdateInstances = 1;
	FAutoConsoleVariableRef CVarCallUpdateInstances(TEXT("Mass.CallUpdateInstances"), GCallUpdateInstances, TEXT("Toggle between UpdateInstances and BatchUpdateTransform."));

	static bool bUseMassEngineISM = true;
	static FAutoConsoleVariableRef CVarUseMassEngineISM(
		TEXT("mass.representation.UseMassEngineISM")
		, bUseMassEngineISM
		, TEXT("When enabled, Mass-owned static-mesh visualization renders through MassEngine dynamic ISM group entities ")
		TEXT("instead of creating UInstancedStaticMeshComponent instances. Latched per UMassRepresentationSubsystem at initialization. ")
		TEXT("External ISMCs registered via AddVisualDescWithISMComponent(s) and custom ISMComponentClass subclasses are unaffected."));

	bool ShouldUseMassEngineISM()
	{
		return bUseMassEngineISM;
	}

#if STATS
	static uint32 LastStatsResetFrame = 0;
#endif // STATS

	void ResetVisualizationInstanceStatsIfNeeded()
	{
#if STATS
		if (LastStatsResetFrame != GFrameNumber)
		{
			SET_DWORD_STAT(STAT_Mass_VisualizationComponent_InstancesRemovedNum, 0);
			SET_DWORD_STAT(STAT_Mass_VisualizationComponent_InstancesAddedNum, 0);
			LastStatsResetFrame = GFrameNumber;
		}
#endif // STATS
	}
} // namespace UE::Mass::Representation

namespace UE::Mass::Representation::Private
{
	static void DeduplicateExternalIDTrackingAdds(FMassISMCSharedData& SharedData
		, TArray<Experimental::FHashElementId>& OutElementIds, int32& OutNumCustomDataFloatsPerInstance)
	{
		const int32 InitialCount = SharedData.GetUpdateInstanceIds().Num();
		OutElementIds.Reset();
		OutNumCustomDataFloatsPerInstance = 0;
		if (InitialCount == 0)
		{
			return;
		}

		OutNumCustomDataFloatsPerInstance = SharedData.GetStaticMeshInstanceCustomFloats().Num() / InitialCount;
		INC_DWORD_STAT_BY(STAT_Mass_VisualizationComponent_InstancesAddedNum, InitialCount);

		FMassISMCSharedData::FEntityToPrimitiveIdMap& SharedIdMap = SharedData.GetMutableEntityPrimitiveToIdMap();
		OutElementIds.SetNumUninitialized(InitialCount);
		for (int32 IDIndex = InitialCount - 1; IDIndex >= 0; --IDIndex)
		{
			bool bWasAlreadyInMap = false;
			const Experimental::FHashElementId ElementId = SharedIdMap.FindOrAddId(SharedData.GetUpdateInstanceIds()[IDIndex]
				, FPrimitiveInstanceId{ INDEX_NONE }, bWasAlreadyInMap);
			if (bWasAlreadyInMap)
			{
				SharedData.RemoveUpdatedInstanceIdsAtSwap(IDIndex, OutNumCustomDataFloatsPerInstance);
				OutElementIds.RemoveAtSwap(IDIndex, EAllowShrinking::No);
			}
			else
			{
				OutElementIds[IDIndex] = ElementId;
			}
		}
	}

	static void ExtractRemovedPrimitiveIds(FMassISMCSharedData& SharedData
		, TArray<FPrimitiveInstanceId>& OutRemovedPrimitiveIds
		, TArray<TPair<FMassEntityHandle, FPrimitiveInstanceId>>* OutRemovedEntries = nullptr)
	{
		const TConstArrayView<FMassEntityHandle> RemoveHandles = SharedData.GetRemoveInstanceIds();
		if (RemoveHandles.IsEmpty())
		{
			return;
		}

		INC_DWORD_STAT_BY(STAT_Mass_VisualizationComponent_InstancesRemovedNum, RemoveHandles.Num());
		FMassISMCSharedData::FEntityToPrimitiveIdMap& SharedIdMap = SharedData.GetMutableEntityPrimitiveToIdMap();
		OutRemovedPrimitiveIds.Reserve(OutRemovedPrimitiveIds.Num() + RemoveHandles.Num());
		if (OutRemovedEntries != nullptr)
		{
			OutRemovedEntries->Reserve(OutRemovedEntries->Num() + RemoveHandles.Num());
		}

		for (const FMassEntityHandle MassInstanceId : RemoveHandles)
		{
			const Experimental::FHashElementId ElementId = SharedIdMap.FindId(MassInstanceId);
			if (ElementId.IsValid())
			{
				const FPrimitiveInstanceId InstanceId = SharedIdMap.GetByElementId(ElementId).Value;
				check(InstanceId.IsValid());
				SharedIdMap.RemoveByElementId(ElementId);
				OutRemovedPrimitiveIds.Add(InstanceId);
				if (OutRemovedEntries != nullptr)
				{
					OutRemovedEntries->Emplace(MassInstanceId, InstanceId);
				}
			}
		}
	}
} // namespace UE::Mass::Representation::Private

UMassRepresentationSubsystem::FMeshDescBackendKey::FMeshDescBackendKey(const FMassStaticMeshInstanceVisualizationMeshDesc& MeshDesc
	, const bool bUseMassEngine)
	: Mesh(MeshDesc.Mesh.Get())
	, ISMComponentClass((bUseMassEngine && MeshDesc.ISMComponentClass == nullptr)
		? UInstancedStaticMeshComponent::StaticClass()
		: MeshDesc.ISMComponentClass.Get())
	, Mobility(MeshDesc.Mobility)
	, bCastShadows(MeshDesc.bCastShadows)
	, bRequiresExternalInstanceIDTracking(MeshDesc.bRequiresExternalInstanceIDTracking)
{
	// Canonicalize quaternion hemisphere (q and -q) and negative zeros (+0.0 and -0.0) so equivalent transforms share one group.
	auto NormalizeZero = [](const double Value) -> double
	{
		return Value == 0.0 ? 0.0 : Value;
	};
	const FVector Translation = MeshDesc.LocalTransform.GetTranslation();
	const FVector Scale = MeshDesc.LocalTransform.GetScale3D();
	FQuat Rotation = MeshDesc.LocalTransform.GetRotation();
	if (Rotation.W < 0.0
		|| (Rotation.W == 0.0 && (Rotation.Z < 0.0
			|| (Rotation.Z == 0.0 && (Rotation.Y < 0.0
				|| (Rotation.Y == 0.0 && Rotation.X < 0.0))))))
	{
		Rotation = -Rotation;
	}
	LocalTransform = FTransform(
		FQuat(NormalizeZero(Rotation.X), NormalizeZero(Rotation.Y), NormalizeZero(Rotation.Z), NormalizeZero(Rotation.W))
		, FVector(NormalizeZero(Translation.X), NormalizeZero(Translation.Y), NormalizeZero(Translation.Z))
		, FVector(NormalizeZero(Scale.X), NormalizeZero(Scale.Y), NormalizeZero(Scale.Z)));

	MaterialOverrides.Reserve(MeshDesc.MaterialOverrides.Num());
	for (const UMaterialInterface* MaterialOverride : MeshDesc.MaterialOverrides)
	{
		MaterialOverrides.Add(MaterialOverride);
	}
}

FStaticMeshInstanceVisualizationDescHandle UMassRepresentationSubsystem::AddInstancedStaticMeshInfo(const FStaticMeshInstanceVisualizationDesc& Desc)
{
	bStaticMeshVisualsClearedForTeardown = false;

	FStaticMeshInstanceVisualizationDescHandle Handle;
	if (InstancedStaticMeshInfosFreeIndices.Num() > 0)
	{
		Handle = InstancedStaticMeshInfosFreeIndices.Pop(EAllowShrinking::No);
		InstancedStaticMeshInfos[Handle.ToIndex()] = FMassInstancedStaticMeshInfo(Desc);
	}
	else
	{
		const int32 AddedInfoIndex = InstancedStaticMeshInfos.Emplace(Desc);
		Handle = FStaticMeshInstanceVisualizationDescHandle(AddedInfoIndex);
	}

	return Handle;
}

FStaticMeshInstanceVisualizationDescHandle UMassRepresentationSubsystem::FindOrAddStaticMeshDesc(const FStaticMeshInstanceVisualizationDesc& Desc)
{
	UE_MT_SCOPED_WRITE_ACCESS(InstancedStaticMeshInfosDetector);
	FStaticMeshInstanceVisualizationDescHandle VisualDescHandle(InstancedStaticMeshInfos.IndexOfByPredicate(
		[&Desc](const FMassInstancedStaticMeshInfo& Info)
		{
			return Info.GetDesc() == Desc;
		}));
	if (!VisualDescHandle.IsValid())
	{
		if (Desc.IsValidForBackend(bUseMassEngineISM))
		{
			for (const FMassStaticMeshInstanceVisualizationMeshDesc& MeshDesc : Desc.Meshes)
			{
				if (MeshDesc.Mesh && (bUseMassEngineISM || MeshDesc.ISMComponentClass))
				{
					MeshDescToISMCMap.FindOrAdd(FMeshDescBackendKey(MeshDesc, bUseMassEngineISM), FISMCSharedDataKey());
				}
			}

			VisualDescHandle = AddInstancedStaticMeshInfo(Desc);
			check(VisualDescHandle.IsValid());

			InstancedSMComponentsRequiringConstructing.Add(VisualDescHandle);
		}
		else
		{
			UE_LOGF(LogMassRepresentation, Warning, "%s: invalid FStaticMeshInstanceVisualizationDesc passed in. Check the contained meshes.", __FUNCTION__);
		}
	}

	return VisualDescHandle;
}

FStaticMeshInstanceVisualizationDescHandle UMassRepresentationSubsystem::AddVisualDescWithISMComponent(const FStaticMeshInstanceVisualizationDesc& Desc, UInstancedStaticMeshComponent& ISMComponent)
{
	TObjectPtr<UInstancedStaticMeshComponent> AsObjectPtr = &ISMComponent;
	return AddVisualDescWithISMComponents(Desc, MakeArrayView(&AsObjectPtr, 1));
}

FStaticMeshInstanceVisualizationDescHandle UMassRepresentationSubsystem::AddVisualDescWithISMComponents(const FStaticMeshInstanceVisualizationDesc& Desc, TArrayView<TObjectPtr<UInstancedStaticMeshComponent>> ISMComponents)
{
	check(Desc.Meshes.Num() == ISMComponents.Num());

	UE_MT_SCOPED_WRITE_ACCESS(InstancedStaticMeshInfosDetector);

	FStaticMeshInstanceVisualizationDescHandle VisualHandle;
	TArray<FISMCSharedDataKey> ISMComponentKeysUsed;
	for (int32 EntryIndex = 0; EntryIndex < Desc.Meshes.Num(); ++EntryIndex)
	{
		const FMassStaticMeshInstanceVisualizationMeshDesc& MeshDesc = Desc.Meshes[EntryIndex];
		if (MeshDesc.Mesh == nullptr || ISMComponents[EntryIndex] == nullptr)
		{
			UE_VLOG_UELOGF(this, LogMassRepresentation, Error, "Empty mesh at index %d while registering FStaticMeshInstanceVisualizationDesc instance", EntryIndex);
			continue;
		}

		if (!VisualHandle.IsValid())
		{
			VisualHandle = AddInstancedStaticMeshInfo(Desc);
			check(VisualHandle.IsValid());
		}

		const FISMCSharedDataKey ISMCKey(ISMComponents[EntryIndex]);
		FMassISMCSharedData& NewData = ISMCSharedData.FindOrAdd(ISMCKey
			, FMassISMCSharedData(ISMComponents[EntryIndex], /*bInRequiresExternalInstanceIDTracking=*/true
				, /*InTransformOffset=*/MeshDesc.LocalTransform));
		InstancedStaticMeshInfos[VisualHandle.ToIndex()].AddISMComponent(NewData);
		ISMComponentMap.Add(ISMCKey, VisualHandle);

		ISMComponentKeysUsed.Add(ISMCKey);
	}

	if (VisualHandle.IsValid())
	{
		BuildLODSignificanceForInfo(InstancedStaticMeshInfos[VisualHandle.ToIndex()], ISMComponentKeysUsed);
	}

	return VisualHandle;
}

const FMassISMCSharedData* UMassRepresentationSubsystem::GetISMCSharedDataForDescriptionIndex(const int32 DescriptionIndex) const
{
	return ISMCSharedData.GetDataForIndex(DescriptionIndex);
}

const FMassISMCSharedData* UMassRepresentationSubsystem::GetISMCSharedDataForInstancedStaticMesh(const UInstancedStaticMeshComponent* ISMC) const
{
	return ISMCSharedData.GetDataForKey(FISMCSharedDataKey(ISMC));
}

bool UMassRepresentationSubsystem::IsStaticMeshDescValid(const FStaticMeshInstanceVisualizationDesc& Desc) const
{
	return Desc.IsValidForBackend(bUseMassEngineISM);
}

void UMassRepresentationSubsystem::ForEachVisibleStaticMeshVisual(const TFunctionRef<void(const UStaticMesh&, int32)> Callback) const
{
	UE_MT_SCOPED_READ_ACCESS(InstancedStaticMeshInfosDetector);

	const UWorld* World = GetWorld();
	if (World == nullptr)
	{
		return;
	}

	const FMassEntityManager* LiveEntityManager = ISMCSharedData.IsEmpty() ? nullptr : GetLiveMassEntityManager();
	for (int32 SharedDataIndex = 0; SharedDataIndex < ISMCSharedData.Num(); ++SharedDataIndex)
	{
		const FMassISMCSharedData* SharedData = ISMCSharedData.GetDataForIndex(SharedDataIndex);
		if (SharedData == nullptr)
		{
			continue;
		}

		if (SharedData->IsMassEngineGroup())
		{
			if (LiveEntityManager == nullptr)
			{
				continue;
			}

			UE::MassEngine::Mesh::FMassISMGroupVisualInfo VisualInfo;
			if (!UE::MassEngine::Mesh::TryGetISMGroupVisualInfo(*LiveEntityManager, SharedData->GetMassISMGroupEntity(), VisualInfo)
				|| !VisualInfo.bIsVisibleInGame
				|| !IsValid(VisualInfo.StaticMesh))
			{
				continue;
			}

			Callback(*VisualInfo.StaticMesh, VisualInfo.NumLiveInstances);
		}
		else
		{
			const UInstancedStaticMeshComponent* ISMC = SharedData->GetISMComponent();
			if (!IsValid(ISMC) || ISMC->GetWorld() != World || !ISMC->IsRegistered() || !ISMC->IsVisible() || ISMC->bHiddenInGame)
			{
				continue;
			}

			const UStaticMesh* StaticMesh = ISMC->GetStaticMesh();
			if (!IsValid(StaticMesh))
			{
				continue;
			}

			Callback(*StaticMesh, ISMC->GetInstanceCount());
		}
	}
}

void UMassRepresentationSubsystem::RemoveVisualDesc(const FStaticMeshInstanceVisualizationDescHandle VisualizationHandle)
{
	UE_MT_SCOPED_WRITE_ACCESS(InstancedStaticMeshInfosDetector);

	if (!InstancedStaticMeshInfos.IsValidIndex(VisualizationHandle.ToIndex()))
	{
		if (bStaticMeshVisualsClearedForTeardown)
		{
			return;
		}
		ensureMsgf(false, TEXT("Invalid VisualizationHandle (%d) passed to RemoveVisualDesc."), VisualizationHandle.ToIndex());
		return;
	}

	FMassInstancedStaticMeshInfo& Info = InstancedStaticMeshInfos[VisualizationHandle.ToIndex()];
	if (Info.IsValid() || !Info.ISMCSharedDataKeys.IsEmpty())
	{
		FMassEntityManager* LiveEntityManager = ISMCSharedData.Num() > 0 ? GetLiveMassEntityManager() : nullptr;
		for (const FISMCSharedDataKey& SharedKey : Info.ISMCSharedDataKeys)
		{
			if (!SharedKey.IsValid())
			{
				continue;
			}

			if (SharedKey.IsMassEntity())
			{
				FMassISMCSharedData* SharedData = ISMCSharedData.Find(SharedKey);
				const int32 RemainingRefs = SharedData != nullptr ? SharedData->OnISMComponentReferenceReleased() : 0;
				if (RemainingRefs > 0)
				{
					continue;
				}

				// Issue destroy for live MassEngine group entities before Info.Reset() drops UStaticMesh and material references.
				if (LiveEntityManager != nullptr)
				{
					UE::MassEngine::Mesh::DestroyISMGroupEntity(*LiveEntityManager, SharedKey.GetMassEntity());
				}
				ISMComponentMap.Remove(SharedKey);
			}
			else
			{
				UInstancedStaticMeshComponent* ISMComponent = SharedKey.ResolveObjectPtrEvenIfGarbage();
				if (!IsValid(ISMComponent))
				{
					continue;
				}

				FMassISMCSharedData* SharedData = ISMCSharedData.Find(SharedKey);
				const int32 RemainingRefs = SharedData != nullptr ? SharedData->OnISMComponentReferenceReleased() : 0;
				if (RemainingRefs > 0)
				{
					continue;
				}

				const bool bValidKey = ISMComponentMap.Contains(SharedKey);
				checkf(bValidKey, TEXT("Failed to find ISMC in ISMComponentMap, path: %s"), *ISMComponent->GetPathName());
				if (bValidKey)
				{
					ISMComponentMap.Remove(SharedKey);
				}
			}

			ISMCSharedData.Remove(SharedKey);
			for (auto MeshMapIt = MeshDescToISMCMap.CreateIterator(); MeshMapIt; ++MeshMapIt)
			{
				if (MeshMapIt.Value() == SharedKey)
				{
					MeshMapIt.RemoveCurrent();
				}
			}
		}
	}
	else
	{
		const UWorld* World = GetWorld();
		const bool bSkippedOnDedicatedServer = bUseMassEngineISM && World != nullptr && World->GetNetMode() == NM_DedicatedServer;
		ensureMsgf(Info.GetDesc().Meshes.Num() == 0 || bSkippedOnDedicatedServer
			, TEXT("Trying to remove visualization data that has already been cleaned"));
	}

	// Always Reset - even if !IsValid() (components not constructed), the Desc can still hold
	// strong TObjectPtr refs to GFP-owned assets that must be released.
	Info.Reset();
	InstancedStaticMeshInfosFreeIndices.Add(VisualizationHandle);
}

FMassEntityManager* UMassRepresentationSubsystem::GetLiveMassEntityManager() const
{
	const UWorld* World = GetWorld();
	if (World == nullptr)
	{
		return nullptr;
	}
	if (UMassEntitySubsystem* EntitySubsystem = World->GetSubsystem<UMassEntitySubsystem>())
	{
		// Check subsystem initialization rather than World->bIsTearingDown so EndPlay and OnWorldCleanup still destroy MassEngine groups.
		if (EntitySubsystem->GetInitializationState().bInitializeCalled)
		{
			return &EntitySubsystem->GetMutableEntityManager();
		}
	}
	return nullptr;
}

void UMassRepresentationSubsystem::ConstructStaticMeshComponents()
{
	bool bNeedsVisualizer = false;
	{
		UE_MT_SCOPED_READ_ACCESS(InstancedStaticMeshInfosDetector);
		for (const FStaticMeshInstanceVisualizationDescHandle VisualDescHandle : InstancedSMComponentsRequiringConstructing)
		{
			if (!InstancedStaticMeshInfos.IsValidIndex(VisualDescHandle.ToIndex()))
			{
				continue;
			}

			const FMassInstancedStaticMeshInfo& Info = InstancedStaticMeshInfos[VisualDescHandle.ToIndex()];
			if (Info.IsValid())
			{
				continue;
			}

			for (const FMassStaticMeshInstanceVisualizationMeshDesc& MeshDesc : Info.Desc.Meshes)
			{
				if (MeshDesc.Mesh == nullptr || !MeshDesc.ISMComponentClass)
				{
					continue;
				}
				const bool bUseMassEngineForMesh = bUseMassEngineISM
					&& (MeshDesc.ISMComponentClass == UInstancedStaticMeshComponent::StaticClass());
				if (!bUseMassEngineForMesh)
				{
					bNeedsVisualizer = true;
					break;
				}
			}
			if (bNeedsVisualizer)
			{
				break;
			}
		}
	}

	// Spawn AMassVisualizer outside the MT write scope so SpawnActor callbacks cannot re-enter under write access.
	UWorld* World = GetWorld();
	if (bNeedsVisualizer && GetVisualizer() == nullptr && World != nullptr)
	{
		SpawnVisualizer(World);
	}

	FMassEntityManager* LiveEntityManager = bUseMassEngineISM ? GetLiveMassEntityManager() : nullptr;
	AActor* ActorOwner = GetVisualizer();
	const bool bWorldTearingDown = (World != nullptr && World->bIsTearingDown);

	TArray<FISMCSharedDataKey> TransientKeys;

	UE_MT_SCOPED_WRITE_ACCESS(InstancedStaticMeshInfosDetector);
	const TArray<FStaticMeshInstanceVisualizationDescHandle> PendingHandles = MoveTemp(InstancedSMComponentsRequiringConstructing);

	for (const FStaticMeshInstanceVisualizationDescHandle VisualDescHandle : PendingHandles)
	{
		if (!ensureMsgf(InstancedStaticMeshInfos.IsValidIndex(VisualDescHandle.ToIndex())
			, TEXT("InstancedStaticMeshInfos (size: %d) is never expected to shrink, so VisualDescHandle (value: %u) being invalid indicates it was wrong from the start.")
			, InstancedStaticMeshInfos.Num(), VisualDescHandle.ToIndex()))
		{
			continue;
		}

		FMassInstancedStaticMeshInfo& Info = InstancedStaticMeshInfos[VisualDescHandle.ToIndex()];

		if (Info.IsValid())
		{
			continue;
		}

		if (Info.Desc.Meshes.Num() == 0)
		{
			UE_LOGF(LogMassRepresentation, Error, "No associated meshes for this instanced static mesh type");
			continue;
		}

		// Requeue descriptors that require a legacy ISMC when AMassVisualizer could not be spawned, unless the world is tearing down.
		if (ActorOwner == nullptr)
		{
			bool bDescNeedsVisualizer = false;
			for (const FMassStaticMeshInstanceVisualizationMeshDesc& MeshDesc : Info.Desc.Meshes)
			{
				if (MeshDesc.Mesh == nullptr || !MeshDesc.ISMComponentClass)
				{
					continue;
				}
				const bool bUseMassEngineForMesh = bUseMassEngineISM
					&& (MeshDesc.ISMComponentClass == UInstancedStaticMeshComponent::StaticClass());
				if (!bUseMassEngineForMesh)
				{
					bDescNeedsVisualizer = true;
					break;
				}
			}
			if (bDescNeedsVisualizer)
			{
				if (!bWorldTearingDown)
				{
					InstancedSMComponentsRequiringConstructing.Add(VisualDescHandle);
				}
				continue;
			}
		}

		TransientKeys.Reset(Info.Desc.Meshes.Num());
		bool bAnyValidKey = false;
		for (const FMassStaticMeshInstanceVisualizationMeshDesc& MeshDesc : Info.Desc.Meshes)
		{
			if (MeshDesc.Mesh == nullptr)
			{
				UE_LOGF(LogMassRepresentation, Warning, "%s: skipping mesh entry with null StaticMesh.", __FUNCTION__);
				TransientKeys.AddDefaulted();
				continue;
			}

			const FMeshDescBackendKey BackendKey(MeshDesc, bUseMassEngineISM);
			FISMCSharedDataKey& ISMCKey = MeshDescToISMCMap.FindOrAdd(BackendKey, FISMCSharedDataKey());
			FMassISMCSharedData* SharedData = ISMCKey.IsValid() ? ISMCSharedData.Find(ISMCKey) : nullptr;

			const bool bUseMassEngineForMesh = bUseMassEngineISM
				&& (MeshDesc.ISMComponentClass == nullptr || MeshDesc.ISMComponentClass == UInstancedStaticMeshComponent::StaticClass());
			if (bUseMassEngineForMesh)
			{
				if (LiveEntityManager == nullptr)
				{
					UE_LOGF(LogMassRepresentation, Warning
						, "%s: skipping MassEngine ISM group for mesh '%ls' because no initialized FMassEntityManager is available."
						, __FUNCTION__, *GetNameSafe(MeshDesc.Mesh));
					TransientKeys.AddDefaulted();
					continue;
				}

				if (SharedData == nullptr
					|| !SharedData->IsMassEngineGroup()
					|| !LiveEntityManager->IsEntityValid(SharedData->GetMassISMGroupEntity())
					|| SharedData->RequiresExternalInstanceIDTracking() != MeshDesc.bRequiresExternalInstanceIDTracking)
				{
					const uint32 MeshDescHash = GetTypeHash(BackendKey);
					UE::MassEngine::Mesh::FMassDynamicISMGroupCreationParams GroupParams;
					GroupParams.StaticMesh = MeshDesc.Mesh;
					GroupParams.VisualizationFlags.CastShadow = MeshDesc.bCastShadows;
					GroupParams.VisualizationFlags.Mobility = MeshDesc.Mobility;
					GroupParams.VisualizationFlags.ReceivesDecals = false;
					GroupParams.InstancingRandomSeed = MeshDescHash != 0 ? static_cast<int32>(MeshDescHash) : 1;
					GroupParams.InstanceStartCullDistance = 0;
					GroupParams.InstanceEndCullDistance = 1000000;
					GroupParams.bUseDeltaManager = MeshDesc.bRequiresExternalInstanceIDTracking;
					GroupParams.OverrideMaterials.Reserve(MeshDesc.MaterialOverrides.Num());
					for (UMaterialInterface* MaterialOverride : MeshDesc.MaterialOverrides)
					{
						GroupParams.OverrideMaterials.Add(MaterialOverride);
					}

					const FMassEntityHandle GroupEntity = UE::MassEngine::Mesh::CreateDynamicISMGroupEntity(*LiveEntityManager, MoveTemp(GroupParams));
					if (!GroupEntity.IsValid())
					{
						TransientKeys.AddDefaulted();
						continue;
					}

					ISMCKey = FISMCSharedDataKey::FromMassEntity(GroupEntity);
					SharedData = &ISMCSharedData.Add(ISMCKey
						, FMassISMCSharedData(GroupEntity, MeshDesc.Mesh, MeshDesc.bRequiresExternalInstanceIDTracking, MeshDesc.LocalTransform));
					ISMComponentMap.Add(ISMCKey, VisualDescHandle);
				}
			}
			else
			{
				if (bUseMassEngineISM)
				{
					UE_LOGF(LogMassRepresentation, Verbose
						, "%s: falling back to legacy ISMC for mesh '%ls' because custom ISMComponentClass '%ls' is requested."
						, __FUNCTION__, *GetNameSafe(MeshDesc.Mesh), *GetNameSafe(MeshDesc.ISMComponentClass));
				}

				if (SharedData != nullptr && SharedData->IsMassEngineGroup())
				{
					SharedData = nullptr;
				}
				UInstancedStaticMeshComponent* ISMC = SharedData ? SharedData->GetMutableISMComponent() : nullptr;

				if (ISMC == nullptr)
				{
					if (!MeshDesc.ISMComponentClass)
					{
						UE_LOGF(LogMassRepresentation, Warning, "%s: skipping legacy ISMC creation for mesh '%ls' because ISMComponentClass is null."
							, __FUNCTION__, *GetNameSafe(MeshDesc.Mesh));
						TransientKeys.AddDefaulted();
						continue;
					}

					check(ActorOwner);
					ISMC = NewObject<UInstancedStaticMeshComponent>(ActorOwner, MeshDesc.ISMComponentClass);
					CA_ASSUME(ISMC);
					REDIRECT_OBJECT_TO_VLOG(ISMC, this);

					ISMCKey = FISMCSharedDataKey(ISMC);

					ISMC->SetStaticMesh(MeshDesc.Mesh);
					for (int32 ElementIndex = 0; ElementIndex < MeshDesc.MaterialOverrides.Num(); ++ElementIndex)
					{
						if (UMaterialInterface* MaterialOverride = MeshDesc.MaterialOverrides[ElementIndex])
						{
							ISMC->SetMaterial(ElementIndex, MaterialOverride);
						}
					}
					ISMC->SetCullDistances(0, 1000000); // @todo: Need to figure out what to do here, either LOD or cull distances.
					ISMC->SetupAttachment(ActorOwner->GetRootComponent());
					ISMC->SetCanEverAffectNavigation(false);
					ISMC->SetCollisionProfileName(UCollisionProfile::NoCollision_ProfileName);
					ISMC->SetCastShadow(MeshDesc.bCastShadows);
					ISMC->Mobility = MeshDesc.Mobility;
					ISMC->SetReceivesDecals(false);
					ISMC->RegisterComponent();

					if (SharedData == nullptr)
					{
						SharedData = &ISMCSharedData.Add(ISMCKey
							, FMassISMCSharedData(ISMC, MeshDesc.bRequiresExternalInstanceIDTracking, MeshDesc.LocalTransform));
					}
					else
					{
						SharedData->SetISMComponent(*ISMC);
					}

					ensureMsgf(ISMComponentMap.Find(ISMCKey) == nullptr
						, TEXT("We've just created the ISMC that's being used here, so this check failing indicates hash-clash."));
					ISMComponentMap.Add(ISMCKey, VisualDescHandle);
				}
			}

			TransientKeys.Add(ISMCKey);
			bAnyValidKey = true;
			check(SharedData);
			Info.AddSharedDataKey(ISMCKey, *SharedData);
		}

		if (bAnyValidKey)
		{
			check(Info.LODSignificanceRanges.Num() == 0);
			BuildLODSignificanceForInfo(Info, TransientKeys);
		}
	}
}

void UMassRepresentationSubsystem::BuildLODSignificanceForInfo(FMassInstancedStaticMeshInfo& Info
	, const TConstArrayView<FISMCSharedDataKey> StaticMeshRefKeys)
{
	TArray<float> AllLODSignificances;
	auto UniqueInsertOrdered = [&AllLODSignificances](const float Significance)
	{
		int32 Index = 0;
		for (; Index < AllLODSignificances.Num(); ++Index)
		{
			// Exact comparison keeps LOD range boundaries contiguous across meshes.
			if (Significance == AllLODSignificances[Index])
			{
				return;
			}
			if (AllLODSignificances[Index] > Significance)
			{
				break;
			}
		}
		AllLODSignificances.Insert(Significance, Index);
	};
	for (int32 MeshIndex = 0; MeshIndex < Info.Desc.Meshes.Num(); ++MeshIndex)
	{
		if (!StaticMeshRefKeys.IsValidIndex(MeshIndex) || !StaticMeshRefKeys[MeshIndex].IsValid())
		{
			continue;
		}
		const FMassStaticMeshInstanceVisualizationMeshDesc& MeshDesc = Info.Desc.Meshes[MeshIndex];
		UniqueInsertOrdered(MeshDesc.MinLODSignificance);
		UniqueInsertOrdered(MeshDesc.MaxLODSignificance);
	}

	if (AllLODSignificances.Num() > 1)
	{
		Info.LODSignificanceRanges.SetNum(AllLODSignificances.Num() - 1);
		for (int32 RangeIndex = 0; RangeIndex < Info.LODSignificanceRanges.Num(); ++RangeIndex)
		{
			FMassLODSignificanceRange& Range = Info.LODSignificanceRanges[RangeIndex];
			Range.MinSignificance = AllLODSignificances[RangeIndex];
			Range.MaxSignificance = AllLODSignificances[RangeIndex + 1];
			Range.ISMCSharedDataPtr = &ISMCSharedData;

			for (int32 MeshIndex = 0; MeshIndex < Info.Desc.Meshes.Num(); ++MeshIndex)
			{
				if (!StaticMeshRefKeys.IsValidIndex(MeshIndex) || !StaticMeshRefKeys[MeshIndex].IsValid())
				{
					continue;
				}
				const FMassStaticMeshInstanceVisualizationMeshDesc& MeshDesc = Info.Desc.Meshes[MeshIndex];
				const bool bAddMeshInRange = (Range.MinSignificance >= MeshDesc.MinLODSignificance && Range.MinSignificance < MeshDesc.MaxLODSignificance);
				if (bAddMeshInRange)
				{
					Range.StaticMeshRefs.AddUnique(StaticMeshRefKeys[MeshIndex]);
				}
			}
		}
	}
}

void UMassRepresentationSubsystem::ClearAllStaticMeshVisualInstances()
{
	UE_MT_SCOPED_WRITE_ACCESS(InstancedStaticMeshInfosDetector);

	FMassEntityManager* LiveEntityManager = !ISMComponentMap.IsEmpty() ? GetLiveMassEntityManager() : nullptr;
	PRAGMA_DISABLE_DEPRECATION_WARNINGS
	const FObjectKey VisualizerActorKey(Visualizer.Get(/*bEvenIfPendingKill=*/true));
	PRAGMA_ENABLE_DEPRECATION_WARNINGS

	for (const TPair<FISMCSharedDataKey, FStaticMeshInstanceVisualizationDescHandle>& Pair : ISMComponentMap)
	{
		if (Pair.Key.IsMassEntity())
		{
			// Issue destroy for live MassEngine group entities before InstancedStaticMeshInfos.Reset() drops UStaticMesh and material references.
			if (LiveEntityManager != nullptr)
			{
				UE::MassEngine::Mesh::DestroyISMGroupEntity(*LiveEntityManager, Pair.Key.GetMassEntity());
			}
		}
		else
		{
			UInstancedStaticMeshComponent* ISMComponent = Pair.Key.ResolveObjectPtrEvenIfGarbage();
			if (!IsValid(ISMComponent))
			{
				continue;
			}
			if (VisualizerActorKey != FObjectKey() && FObjectKey(ISMComponent->GetOuter()) == VisualizerActorKey)
			{
				ISMComponent->ClearInstances();
				ISMComponent->DestroyComponent();
			}
			else if (const FMassISMCSharedData* SharedData = ISMCSharedData.Find(Pair.Key))
			{
				// Remove only Mass-tracked instances from externally owned ISMCs without destroying the component.
				TArray<FPrimitiveInstanceId> TrackedInstanceIds;
				const FMassISMCSharedData::FEntityToPrimitiveIdMap& EntityIdMap = SharedData->GetEntityPrimitiveToIdMap();
				TrackedInstanceIds.Reserve(EntityIdMap.Num() + SharedData->SubInstanceToPrimitiveIdMap.Num());
				for (auto It = EntityIdMap.begin(); It != EntityIdMap.end(); ++It)
				{
					if ((*It).Value.IsValid())
					{
						TrackedInstanceIds.Add((*It).Value);
					}
				}
				for (auto SubIt = SharedData->SubInstanceToPrimitiveIdMap.begin(); SubIt != SharedData->SubInstanceToPrimitiveIdMap.end(); ++SubIt)
				{
					if ((*SubIt).Value.IsValid())
					{
						TrackedInstanceIds.Add((*SubIt).Value);
					}
				}
				if (!TrackedInstanceIds.IsEmpty())
				{
					ISMComponent->RemoveInstancesById(TrackedInstanceIds, /*bUpdateNavigation=*/false);
				}
			}
		}
	}

	ISMComponentMap.Reset();
	MeshDescToISMCMap.Reset();
	ISMCSharedData.Reset();
	InstancedSMComponentsRequiringConstructing.Reset();
	InstancedStaticMeshInfos.Reset();
	InstancedStaticMeshInfosFreeIndices.Reset();
}

void UMassRepresentationSubsystem::ScrubVisualizerOwnedStaticMeshComponents(const FObjectKey VisualizerActorKey
	, TArray<TWeakObjectPtr<UInstancedStaticMeshComponent>>& OutOwnedISMCsToDestroy)
{
	if (VisualizerActorKey == FObjectKey())
	{
		return;
	}

	UE_MT_SCOPED_WRITE_ACCESS(InstancedStaticMeshInfosDetector);

	TSet<FISMCSharedDataKey> OwnedKeys;
	for (const TPair<FISMCSharedDataKey, FStaticMeshInstanceVisualizationDescHandle>& Pair : ISMComponentMap)
	{
		if (Pair.Key.IsMassEntity())
		{
			continue;
		}

		UInstancedStaticMeshComponent* ISMComponent = Pair.Key.ResolveObjectPtrEvenIfGarbage();
		if (ISMComponent != nullptr && FObjectKey(ISMComponent->GetOuter()) == VisualizerActorKey)
		{
			OwnedKeys.Add(Pair.Key);
			if (IsValid(ISMComponent))
			{
				OutOwnedISMCsToDestroy.Add(ISMComponent);
			}
		}
	}

	if (OwnedKeys.IsEmpty())
	{
		return;
	}

	for (const FISMCSharedDataKey& OwnedKey : OwnedKeys)
	{
		ISMComponentMap.Remove(OwnedKey);
		ISMCSharedData.Remove(OwnedKey);
	}

	for (auto MeshMapIt = MeshDescToISMCMap.CreateIterator(); MeshMapIt; ++MeshMapIt)
	{
		if (OwnedKeys.Contains(MeshMapIt.Value()))
		{
			MeshMapIt.RemoveCurrent();
		}
	}

	for (FMassInstancedStaticMeshInfo& Info : InstancedStaticMeshInfos)
	{
		const int32 RemovedKeys = Info.ISMCSharedDataKeys.RemoveAll(
			[&OwnedKeys](const FISMCSharedDataKey& Key)
			{
				return OwnedKeys.Contains(Key);
			});

		if (RemovedKeys == 0)
		{
			continue;
		}

		Info.InstancedStaticMeshComponents.RemoveAll(
			[VisualizerActorKey](const TWeakObjectPtr<UInstancedStaticMeshComponent>& WeakISMC)
			{
				const UInstancedStaticMeshComponent* ISMC = WeakISMC.Get(/*bEvenIfPendingKill=*/true);
				return ISMC == nullptr || FObjectKey(ISMC->GetOuter()) == VisualizerActorKey;
			});

		if (Info.ISMCSharedDataKeys.IsEmpty())
		{
			// Reserve the descriptor slot without pushing to InstancedStaticMeshInfosFreeIndices
			// so live entity handles cannot alias new descriptors.
			Info.Reset();
		}
		else
		{
			// Keep LODSignificanceRanges and StaticMeshRefs slots intact (replacing scrubbed keys with invalid
			// placeholders) so PrevLODSignificance lookups and StaticMeshIndex values on surviving entries stay valid.
			for (FMassLODSignificanceRange& Range : Info.LODSignificanceRanges)
			{
				for (FISMCSharedDataKey& RefKey : Range.StaticMeshRefs)
				{
					if (OwnedKeys.Contains(RefKey))
					{
						RefKey = FISMCSharedDataKey();
					}
				}
			}

			// Clear scrubbed legacy mesh entries in Info.Desc so a subsequent FindOrAddStaticMeshDesc
			// for the full mixed descriptor allocates and constructs a fresh entry instead of returning
			// this partially scrubbed slot.
			for (FMassStaticMeshInstanceVisualizationMeshDesc& MeshDesc : Info.Desc.Meshes)
			{
				const bool bUseMassEngineForMesh = bUseMassEngineISM
					&& (MeshDesc.ISMComponentClass == nullptr || MeshDesc.ISMComponentClass == UInstancedStaticMeshComponent::StaticClass());
				if (!bUseMassEngineForMesh && MeshDesc.ISMComponentClass)
				{
					MeshDesc.Mesh = nullptr;
				}
			}
		}
	}
}

FMassInstancedStaticMeshInfoArrayView UMassRepresentationSubsystem::GetMutableInstancedStaticMeshInfos()
{
	FMassInstancedStaticMeshInfoArrayView View = MAKE_MASS_INSTANCED_STATIC_MESH_INFO_ARRAY_VIEW(MakeArrayView(InstancedStaticMeshInfos), InstancedStaticMeshInfosDetector);
	return MoveTemp(View);
}

void UMassRepresentationSubsystem::DirtyStaticMeshInstances()
{
	{
		UE_MT_SCOPED_WRITE_ACCESS(InstancedStaticMeshInfosDetector);
		for (FMassInstancedStaticMeshInfo& Info : InstancedStaticMeshInfos)
		{
			for (TWeakObjectPtr<UInstancedStaticMeshComponent> InstancedStaticMeshComponent : Info.InstancedStaticMeshComponents)
			{
				if (InstancedStaticMeshComponent.IsValid())
				{
					InstancedStaticMeshComponent->MarkRenderStateDirty();
				}
			}
		}

		if (FMassEntityManager* LiveEntityManager = GetLiveMassEntityManager())
		{
			for (int32 SharedDataIndex = 0; SharedDataIndex < ISMCSharedData.Num(); ++SharedDataIndex)
			{
				const FMassISMCSharedData& SharedData = ISMCSharedData.GetAtIndex(SharedDataIndex);
				if (SharedData.IsMassEngineGroup())
				{
					UE::MassEngine::Mesh::InvalidateDynamicISMGroupRenderState(*LiveEntityManager, SharedData.GetMassISMGroupEntity());
				}
			}
		}
	}

	if (UMassVisualizationComponent* VisComp = GetVisualizationComponent())
	{
		VisComp->DirtyVisuals();
	}
}

void UMassRepresentationSubsystem::BeginVisualChanges()
{
	TRACE_CPUPROFILER_EVENT_SCOPE_STR("MassRepresentationSubsystem BeginVisualChanges")

	if (!InstancedSMComponentsRequiringConstructing.IsEmpty())
	{
		ConstructStaticMeshComponents();
	}

	if (UMassVisualizationComponent* VisComp = GetVisualizationComponent())
	{
		VisComp->BeginVisualChanges();
	}
}

void UMassRepresentationSubsystem::HandleChangesWithExternalIDTracking(UInstancedStaticMeshComponent& ISMComponent, FMassISMCSharedData& SharedData)
{
	if (!SharedData.HasUpdatesToApply())
	{
		return;
	}

	SCOPE_CYCLE_COUNTER(STAT_Mass_VisualizationComponent_HandleChangesWithExternalIDTracking);

	ProcessRemoves(ISMComponent, SharedData, /*bUpdateNavigation=*/false);

	// Only performs Adds; updates are filtered out along with duplicates.
	TArray<FMassEntityHandle>& EntityHandles = SharedData.UpdateInstanceIds;
	if (!EntityHandles.IsEmpty())
	{
		FMassISMCSharedData::FEntityToPrimitiveIdMap& SharedIdMap = SharedData.GetMutableEntityPrimitiveToIdMap();
		TArray<Experimental::FHashElementId> ElementIds;
		int32 NumCustomDataFloatsPerInstance = 0;
		UE::Mass::Representation::Private::DeduplicateExternalIDTrackingAdds(SharedData, ElementIds, NumCustomDataFloatsPerInstance);

		if (!EntityHandles.IsEmpty())
		{
			check(ElementIds.Num() == EntityHandles.Num());

			const TArray<FTransform>& InstanceTransforms = SharedData.GetStaticMeshInstanceTransformsArray();
			TConstArrayView<float> CustomFloatData = SharedData.GetStaticMeshInstanceCustomFloats();

			const int32 StartingCount = ISMComponent.GetNumInstances();
			const bool bInitiallyEmpty = (StartingCount == 0);
			ensure(bInitiallyEmpty || ISMComponent.NumCustomDataFloats == NumCustomDataFloatsPerInstance);
			if (bInitiallyEmpty && NumCustomDataFloatsPerInstance > 0 && ISMComponent.Mobility != EComponentMobility::Static)
			{
				ISMComponent.SetNumCustomDataFloats(NumCustomDataFloatsPerInstance);
			}

			check(EntityHandles.Num() == InstanceTransforms.Num());
			TArray<FPrimitiveInstanceId> NewIds = ISMComponent.AddInstancesById(InstanceTransforms, /*bWorldSpace=*/true, /*bUpdateNavigation=*/bInitiallyEmpty);
			check(EntityHandles.Num() == NewIds.Num());
			for (int32 EntityHandleIndex = 0; EntityHandleIndex < EntityHandles.Num(); ++EntityHandleIndex)
			{
				SharedIdMap.GetByElementId(ElementIds[EntityHandleIndex]).Value = NewIds[EntityHandleIndex];
			}

			ISMComponent.SetCustomData(StartingCount, StartingCount + EntityHandles.Num() - 1, CustomFloatData);
		}
	}
}

bool UMassRepresentationSubsystem::HandleMassEngineChangesWithExternalIDTracking(FMassEntityManager& InEntityManager, FMassISMCSharedData& SharedData)
{
	if (!SharedData.HasUpdatesToApply())
	{
		return true;
	}

	const FMassEntityHandle GroupEntity = SharedData.GetMassISMGroupEntity();
	if (!InEntityManager.IsEntityValid(GroupEntity))
	{
		if (!SharedData.bInvalidMassEngineGroupLogged)
		{
			SharedData.bInvalidMassEngineGroupLogged = true;
			UE_LOGF(LogMassRepresentation, Warning
				, "%s: dropping pending updates for mesh '%ls' because its MassEngine ISM group entity (%d:%d) is no longer valid."
				, __FUNCTION__, *GetNameSafe(SharedData.GetGroupStaticMesh()), GroupEntity.Index, GroupEntity.SerialNumber);
		}
		SharedData.GetMutableEntityPrimitiveToIdMap().Empty();
		return true;
	}
	if (!InEntityManager.IsEntityBuilt(GroupEntity))
	{
		return false;
	}

	SCOPE_CYCLE_COUNTER(STAT_Mass_VisualizationComponent_HandleChangesWithExternalIDTracking);

	FMassISMCSharedData::FEntityToPrimitiveIdMap& SharedIdMap = SharedData.GetMutableEntityPrimitiveToIdMap();

	TArray<FPrimitiveInstanceId> RemovePrimitiveIds;
	TArray<TPair<FMassEntityHandle, FPrimitiveInstanceId>> RemovedEntries;
	UE::Mass::Representation::Private::ExtractRemovedPrimitiveIds(SharedData, RemovePrimitiveIds, &RemovedEntries);

	TArray<FMassEntityHandle>& EntityHandles = SharedData.UpdateInstanceIds;
	TArray<Experimental::FHashElementId> AddedElementIds;
	int32 NumCustomDataFloatsPerInstance = 0;
	UE::Mass::Representation::Private::DeduplicateExternalIDTrackingAdds(SharedData, AddedElementIds, NumCustomDataFloatsPerInstance);

	if (RemovePrimitiveIds.IsEmpty() && EntityHandles.IsEmpty())
	{
		return true;
	}

	TArray<FPrimitiveInstanceId> AddedPrimitiveIds;
	UE::MassEngine::Mesh::FMassISMDeltaBatchUpdate Delta;
	Delta.RemoveIds = RemovePrimitiveIds;
	Delta.AddTransforms = SharedData.GetStaticMeshInstanceTransforms();
	Delta.AddCustomDataFloats = SharedData.GetStaticMeshInstanceCustomFloats();
	Delta.NumCustomDataFloatsPerInstance = NumCustomDataFloatsPerInstance;

	if (!UE::MassEngine::Mesh::ApplyDynamicISMGroupDelta(InEntityManager, GroupEntity, Delta, &AddedPrimitiveIds))
	{
		for (const Experimental::FHashElementId ElementId : AddedElementIds)
		{
			SharedIdMap.RemoveByElementId(ElementId);
		}
		for (const TPair<FMassEntityHandle, FPrimitiveInstanceId>& RemovedEntry : RemovedEntries)
		{
			SharedIdMap.FindOrAdd(RemovedEntry.Key, RemovedEntry.Value);
		}
		return false;
	}

	if (ensure(AddedElementIds.Num() == AddedPrimitiveIds.Num()))
	{
		for (int32 AddedIndex = 0; AddedIndex < AddedElementIds.Num(); ++AddedIndex)
		{
			SharedIdMap.GetByElementId(AddedElementIds[AddedIndex]).Value = AddedPrimitiveIds[AddedIndex];
		}
	}
	return true;
}

void UMassRepresentationSubsystem::ProcessRemoves(UInstancedStaticMeshComponent& ISMComponent, FMassISMCSharedData& SharedData, const bool bUpdateNavigation /*= true*/)
{
	if (!SharedData.GetRemoveInstanceIds().IsEmpty())
	{
		TConstArrayView<FMassEntityHandle> EntityHandles = SharedData.GetRemoveInstanceIds();
		TArray<FPrimitiveInstanceId> ISMInstanceIds;
		UE::Mass::Representation::Private::ExtractRemovedPrimitiveIds(SharedData, ISMInstanceIds);

		if (SharedData.SubInstanceToPrimitiveIdMap.Num() > 0)
		{
			TSet<FMassEntityHandle> RemoveEntitySet;
			RemoveEntitySet.Reserve(EntityHandles.Num());
			for (const FMassEntityHandle MassInstanceId : EntityHandles)
			{
				RemoveEntitySet.Add(MassInstanceId);
			}

			FMassISMCSharedData::FSubInstanceToPrimitiveIdMap& SubIdMap = SharedData.SubInstanceToPrimitiveIdMap;
			TArray<Experimental::FHashElementId> SubElementsToRemove;
			for (auto SubIt = SubIdMap.begin(); SubIt != SubIdMap.end(); ++SubIt)
			{
				if (RemoveEntitySet.Contains((*SubIt).Key.EntityHandle))
				{
					const FPrimitiveInstanceId InstanceId = (*SubIt).Value;
					check(InstanceId.IsValid());
					ISMInstanceIds.Add(InstanceId);
					SubElementsToRemove.Add(SubIt.GetElementId());
				}
			}
			for (const Experimental::FHashElementId ElementId : SubElementsToRemove)
			{
				SubIdMap.RemoveByElementId(ElementId);
			}
		}

		ISMComponent.RemoveInstancesById(ISMInstanceIds, bUpdateNavigation);
	}
}

void UMassRepresentationSubsystem::EndVisualChanges()
{
	TRACE_CPUPROFILER_EVENT_SCOPE_STR("MassRepresentationSubsystem EndVisualChanges")
	SCOPE_CYCLE_COUNTER(STAT_Mass_RepresentationSubsystem_EndVisualChanges);

	UE::Mass::Representation::ResetVisualizationInstanceStatsIfNeeded();

	if (!InstancedSMComponentsRequiringConstructing.IsEmpty())
	{
		ConstructStaticMeshComponents();
	}

	FMassEntityManager* LiveEntityManager = ISMCSharedData.Num() > 0 ? GetLiveMassEntityManager() : nullptr;

	for (FMassISMCSharedDataMap::FDirtyIterator It(ISMCSharedData); It; ++It)
	{
		FMassISMCSharedData& SharedData = *It;

		if (SharedData.IsMassEngineGroup())
		{
			if (LiveEntityManager != nullptr)
			{
				if (SharedData.RequiresExternalInstanceIDTracking())
				{
					if (HandleMassEngineChangesWithExternalIDTracking(*LiveEntityManager, SharedData))
					{
						It.ClearDirtyFlag();
						++SharedData.ComponentInstanceIdTouchCounter;
						SharedData.ResetAccumulatedData();
					}
					continue;
				}

				const FMassEntityHandle GroupEntity = SharedData.GetMassISMGroupEntity();
				if (!LiveEntityManager->IsEntityValid(GroupEntity))
				{
					if (!SharedData.bInvalidMassEngineGroupLogged)
					{
						SharedData.bInvalidMassEngineGroupLogged = true;
						UE_LOGF(LogMassRepresentation, Warning
							, "%s: dropping dense updates for mesh '%ls' because its MassEngine ISM group entity (%d:%d) is no longer valid."
							, __FUNCTION__, *GetNameSafe(SharedData.GetGroupStaticMesh()), GroupEntity.Index, GroupEntity.SerialNumber);
					}
					SharedData.bHasLiveMassEngineInstances = false;
					It.ClearDirtyFlag();
					SharedData.ResetAccumulatedData();
					continue;
				}

				const int32 NumInstances = SharedData.StaticMeshInstanceTransforms.Num();
				if (NumInstances == 0)
				{
					if (SharedData.bHasLiveMassEngineInstances)
					{
						UE::MassEngine::Mesh::FMassISMDenseBatchUpdate EmptyBatch;
						if (UE::MassEngine::Mesh::UpdateDynamicISMGroupDense(*LiveEntityManager, GroupEntity, EmptyBatch))
						{
							SharedData.bHasLiveMassEngineInstances = false;
							++SharedData.ComponentInstanceIdTouchCounter;
							It.ClearDirtyFlag();
						}
					}
					else
					{
						It.ClearDirtyFlag();
					}
				}
				else
				{
					const int32 NumCustomDataFloats = SharedData.StaticMeshInstanceCustomFloats.Num() / NumInstances;
					ensure(NumCustomDataFloats == 0 || (SharedData.StaticMeshInstanceCustomFloats.Num() == NumCustomDataFloats * NumInstances));

					const FBoxSphereBounds Bounds = UE::MassEngine::Mesh::ComputeInstanceGroupBounds(
						SharedData.GetGroupStaticMesh(), SharedData.StaticMeshInstanceTransforms);
					UE::MassEngine::Mesh::FMassISMDenseBatchUpdate Batch;
					Batch.Transforms = MoveTemp(SharedData.StaticMeshInstanceTransforms);
					Batch.PrevTransforms = MoveTemp(SharedData.StaticMeshInstancePrevTransforms);
					Batch.CustomDataFloats = MoveTemp(SharedData.StaticMeshInstanceCustomFloats);
					Batch.InstanceEntityHandles = MoveTemp(SharedData.UpdateInstanceIds);
					Batch.InstanceSubIndices = MoveTemp(SharedData.UpdateSubInstanceIds);
					Batch.NumCustomDataFloats = NumCustomDataFloats;
					Batch.LocalBounds = Bounds;
					Batch.WorldBounds = Bounds;

					if (UE::MassEngine::Mesh::UpdateDynamicISMGroupDense(*LiveEntityManager, GroupEntity, Batch))
					{
						SharedData.bHasLiveMassEngineInstances = true;
						++SharedData.ComponentInstanceIdTouchCounter;
					}
					// Keep any unused arrays' warm capacity back on SharedData (worker only moved arrays needed for this batch).
					SharedData.StaticMeshInstanceTransforms = MoveTemp(Batch.Transforms);
					SharedData.StaticMeshInstancePrevTransforms = MoveTemp(Batch.PrevTransforms);
					SharedData.StaticMeshInstanceCustomFloats = MoveTemp(Batch.CustomDataFloats);
					SharedData.UpdateInstanceIds = MoveTemp(Batch.InstanceEntityHandles);
					SharedData.UpdateSubInstanceIds = MoveTemp(Batch.InstanceSubIndices);
					// Keep dirty flag set while live so a subsequent frame with 0 batched entities sends the clear-to-0 update.
				}
			}

			SharedData.ResetAccumulatedData();
			continue;
		}

		UInstancedStaticMeshComponent* ISMComponent = SharedData.GetMutableISMComponent();
		if (IsValid(ISMComponent))
		{
			ensureMsgf(!Cast<UHierarchicalInstancedStaticMeshComponent>(ISMComponent)
				, TEXT("UMassRepresentationSubsystem does not support driving a HISM, since it is not suitable for rapid updates, replace `%s`.")
				, *ISMComponent->GetFullName());

			if (SharedData.RequiresExternalInstanceIDTracking())
			{
				HandleChangesWithExternalIDTracking(*ISMComponent, SharedData);
				It.ClearDirtyFlag();
			}
			else
			{
				ProcessRemoves(*ISMComponent, SharedData);

				const int32 NumCustomDataFloats = SharedData.StaticMeshInstanceCustomFloats.Num() / (FMath::Max(1, SharedData.UpdateInstanceIds.Num()));
				ensure(NumCustomDataFloats == 0 || (SharedData.StaticMeshInstanceCustomFloats.Num() == NumCustomDataFloats * SharedData.UpdateInstanceIds.Num()));
				ISMComponent->SetNumCustomDataFloats(NumCustomDataFloats);
				TArray<FMassEntityHandle>& EntityHandles = SharedData.UpdateInstanceIds;
				const TArray<uint32>& SubInstanceIds = SharedData.UpdateSubInstanceIds;
				const bool bHasSubInstanceIds = !SubInstanceIds.IsEmpty();
				check(!bHasSubInstanceIds || SubInstanceIds.Num() == EntityHandles.Num());
				{
					FMassISMCSharedData::FEntityToPrimitiveIdMap& SharedIdMap = SharedData.GetMutableEntityPrimitiveToIdMap();
					FMassISMCSharedData::FSubInstanceToPrimitiveIdMap& SubIdMap = SharedData.SubInstanceToPrimitiveIdMap;
					TBitArray<> Unprocessed;
					Unprocessed.SetNum(static_cast<int32>(SharedIdMap.GetMaxIndex()), true);
					TBitArray<> UnprocessedSubInstances;
					if (SubIdMap.Num() > 0)
					{
						UnprocessedSubInstances.SetNum(static_cast<int32>(SubIdMap.GetMaxIndex()), true);
					}

					TConstArrayView<FTransform> PrevInstanceTransforms = SharedData.GetStaticMeshInstancePrevTransforms();
					TConstArrayView<FTransform> InstanceTransforms = SharedData.GetStaticMeshInstanceTransformsArray();
					TConstArrayView<float> CustomDataFloats = SharedData.GetStaticMeshInstanceCustomFloats();

					ISMComponent->SetHasPerInstancePrevTransforms(!PrevInstanceTransforms.IsEmpty());

					struct FAddItem
					{
						Experimental::FHashElementId ElementId;
						int32 IDIndex;
						bool bIsSubInstance;
					};
					TArray<FAddItem> ToAdd;
					ToAdd.Reserve(EntityHandles.Num());
					auto TryResolveEntry = []<typename IdMapType, typename KeyType>(
						IdMapType& IdMap
						, TBitArray<>& UnprocessedBits
						, const KeyType& Key
						, Experimental::FHashElementId& OutElementId
						, bool& bOutWasAlreadyInMap
						, FPrimitiveInstanceId& OutId) -> bool
					{
						OutElementId = IdMap.FindOrAddId(Key, FPrimitiveInstanceId{ INDEX_NONE }, bOutWasAlreadyInMap);
						if (bOutWasAlreadyInMap && !UnprocessedBits[OutElementId.GetIndex()])
						{
							return false;
						}
						OutId = IdMap.GetByElementId(OutElementId).Value;
						UnprocessedBits.SetNum(static_cast<int32>(IdMap.GetMaxIndex()), true);
						UnprocessedBits[OutElementId.GetIndex()] = false;
						return true;
					};

					for (int32 IDIndex = 0; IDIndex < EntityHandles.Num(); ++IDIndex)
					{
						const uint32 SubInstanceIndex = bHasSubInstanceIds ? SubInstanceIds[IDIndex] : 0;
						const bool bIsSubInstance = (SubInstanceIndex != 0);
						bool bWasAlreadyInMap = false;
						Experimental::FHashElementId ElementId;
						FPrimitiveInstanceId Id;

						const bool bShouldProcess = bIsSubInstance
							? TryResolveEntry(SubIdMap, UnprocessedSubInstances
								, FMassISMCSharedData::FMassISMSubInstanceKey{ EntityHandles[IDIndex], SubInstanceIndex }
								, ElementId, bWasAlreadyInMap, Id)
							: TryResolveEntry(SharedIdMap, Unprocessed, EntityHandles[IDIndex], ElementId, bWasAlreadyInMap, Id);
						if (!bShouldProcess)
						{
							continue;
						}

						if (!Id.IsValid())
						{
							check(!bWasAlreadyInMap);
							ToAdd.Emplace(FAddItem{ ElementId, IDIndex, bIsSubInstance });
						}
						else
						{
							ISMComponent->UpdateInstanceTransformById(Id, InstanceTransforms[IDIndex]);
							if (!PrevInstanceTransforms.IsEmpty())
							{
								ISMComponent->SetPreviousTransformById(Id, PrevInstanceTransforms[IDIndex]);
							}
							if (!CustomDataFloats.IsEmpty())
							{
								ISMComponent->SetCustomDataById(Id, MakeArrayView(CustomDataFloats.GetData() + IDIndex * NumCustomDataFloats, NumCustomDataFloats));
							}
						}
					}

					TArray<FPrimitiveInstanceId> RemovedISMInstanceIds;
					RemovedISMInstanceIds.Reserve(Unprocessed.Num() + UnprocessedSubInstances.Num());
					{
						auto CollectUnprocessedRemovals = [&RemovedISMInstanceIds]<typename IdMapType>(
							IdMapType& IdMap
							, const TBitArray<>& UnprocessedBits) -> void
						{
							for (TConstSetBitIterator<> BitIt(UnprocessedBits); BitIt; ++BitIt)
							{
								const Experimental::FHashElementId ElementId(BitIt.GetIndex());
								if (IdMap.ContainsElementId(ElementId))
								{
									const FPrimitiveInstanceId InstanceId = IdMap.GetByElementId(ElementId).Value;
									check(InstanceId.IsValid());
									IdMap.RemoveByElementId(ElementId);
									RemovedISMInstanceIds.Add(InstanceId);
								}
							}
						};
						CollectUnprocessedRemovals(SharedIdMap, Unprocessed);
						CollectUnprocessedRemovals(SubIdMap, UnprocessedSubInstances);
						ISMComponent->RemoveInstancesById(RemovedISMInstanceIds);
					}

					for (const FAddItem& AddItem : ToAdd)
					{
						FPrimitiveInstanceId Id = ISMComponent->AddInstanceById(InstanceTransforms[AddItem.IDIndex]);
						FPrimitiveInstanceId& StoredId = AddItem.bIsSubInstance
							? SubIdMap.GetByElementId(AddItem.ElementId).Value
							: SharedIdMap.GetByElementId(AddItem.ElementId).Value;
						check(!StoredId.IsValid());
						StoredId = Id;

						if (!PrevInstanceTransforms.IsEmpty())
						{
							ISMComponent->SetPreviousTransformById(Id, PrevInstanceTransforms[AddItem.IDIndex]);
						}
						if (!CustomDataFloats.IsEmpty())
						{
							ISMComponent->SetCustomDataById(Id, MakeArrayView(CustomDataFloats.GetData() + AddItem.IDIndex * NumCustomDataFloats, NumCustomDataFloats));
						}
					}
				}
			}

			++SharedData.ComponentInstanceIdTouchCounter;
		}

		SharedData.ResetAccumulatedData();
	}

	if (UMassVisualizationComponent* VisComp = GetVisualizationComponent())
	{
		VisComp->EndVisualChanges();
	}
}

//---------------------------------------------------------------
// FMassLODSignificanceRange
//---------------------------------------------------------------

void FMassLODSignificanceRange::AddBatchedTransform(const FMassEntityHandle EntityHandle, const FTransform& Transform, const FTransform& PrevTransform
	, const TConstArrayView<FISMCSharedDataKey> ExcludeStaticMeshRefs, const uint32 SubInstanceIndex)
{
	check(ISMCSharedDataPtr);
	for (int32 StaticMeshIndex = 0; StaticMeshIndex < StaticMeshRefs.Num(); ++StaticMeshIndex)
	{
		if (!StaticMeshRefs[StaticMeshIndex].IsValid() || ExcludeStaticMeshRefs.Contains(StaticMeshRefs[StaticMeshIndex]))
		{
			continue;
		}

		if (FMassISMCSharedData* SharedData = ISMCSharedDataPtr->GetAndMarkDirty(StaticMeshRefs[StaticMeshIndex]))
		{
			if (SubInstanceIndex != 0)
			{
				ensureMsgf(!SharedData->RequiresExternalInstanceIDTracking()
					, TEXT("SubInstanceIndex (%u) is not supported with bRequiresExternalInstanceIDTracking."), SubInstanceIndex);
				if (SharedData->UpdateSubInstanceIds.IsEmpty())
				{
					SharedData->UpdateSubInstanceIds.SetNumZeroed(SharedData->UpdateInstanceIds.Num());
				}
				SharedData->UpdateSubInstanceIds.Add(SubInstanceIndex);
			}
			else if (!SharedData->UpdateSubInstanceIds.IsEmpty())
			{
				SharedData->UpdateSubInstanceIds.Add(0);
			}

			SharedData->UpdateInstanceIds.Add(EntityHandle);

			SharedData->StaticMeshInstanceTransforms.Add(SharedData->LocalTransform * Transform);
			SharedData->StaticMeshInstancePrevTransforms.Add(SharedData->LocalTransform * PrevTransform);
		}
	}
}

void FMassLODSignificanceRange::AddBatchedCustomDataFloats(const TArray<float>& CustomFloats, const TArray<FISMCSharedDataKey>& ExcludeStaticMeshRefs)
{
	check(ISMCSharedDataPtr);
	for (int32 StaticMeshIndex = 0; StaticMeshIndex < StaticMeshRefs.Num(); ++StaticMeshIndex)
	{
		if (!StaticMeshRefs[StaticMeshIndex].IsValid() || ExcludeStaticMeshRefs.Contains(StaticMeshRefs[StaticMeshIndex]))
		{
			continue;
		}

		if (FMassISMCSharedData* SharedData = ISMCSharedDataPtr->GetAndMarkDirty(StaticMeshRefs[StaticMeshIndex]))
		{
			SharedData->StaticMeshInstanceCustomFloats.Append(CustomFloats);
		}
	}
}

void FMassLODSignificanceRange::AddInstance(const FMassEntityHandle EntityHandle, const FTransform& Transform)
{
	check(ISMCSharedDataPtr);
	for (int32 StaticMeshIndex = 0; StaticMeshIndex < StaticMeshRefs.Num(); ++StaticMeshIndex)
	{
		if (!StaticMeshRefs[StaticMeshIndex].IsValid())
		{
			continue;
		}
		if (FMassISMCSharedData* SharedData = ISMCSharedDataPtr->GetAndMarkDirty(StaticMeshRefs[StaticMeshIndex]))
		{
			if (!SharedData->UpdateSubInstanceIds.IsEmpty())
			{
				SharedData->UpdateSubInstanceIds.Add(0);
			}
			SharedData->UpdateInstanceIds.Add(EntityHandle);

			FTransform AdjustedTransform{ SharedData->LocalTransform * Transform };

			SharedData->StaticMeshInstanceTransforms.Add(AdjustedTransform);
			SharedData->StaticMeshInstancePrevTransforms.Add(AdjustedTransform);
		}
	}
}

void FMassLODSignificanceRange::RemoveInstance(const FMassEntityHandle EntityHandle)
{
	check(ISMCSharedDataPtr);
	for (int32 StaticMeshIndex = 0; StaticMeshIndex < StaticMeshRefs.Num(); ++StaticMeshIndex)
	{
		if (!StaticMeshRefs[StaticMeshIndex].IsValid())
		{
			continue;
		}
		if (FMassISMCSharedData* SharedData = ISMCSharedDataPtr->GetAndMarkDirty(StaticMeshRefs[StaticMeshIndex]))
		{
			SharedData->RemoveInstanceIds.Add(EntityHandle);
		}
	}
}

void FMassLODSignificanceRange::WriteCustomDataFloatsAtStartIndex(int32 StaticMeshIndex, const TArrayView<float>& CustomFloats, const int32 FloatsPerInstance, const int32 StartFloatIndex, const TArray<FISMCSharedDataKey>& ExcludeStaticMeshRefs)
{
	check(ISMCSharedDataPtr);
	if (StaticMeshRefs.IsValidIndex(StaticMeshIndex))
	{
		if (!StaticMeshRefs[StaticMeshIndex].IsValid() || ExcludeStaticMeshRefs.Contains(StaticMeshRefs[StaticMeshIndex]))
		{
			return;
		}

		if (FMassISMCSharedData* SharedData = ISMCSharedDataPtr->GetAndMarkDirty(StaticMeshRefs[StaticMeshIndex]))
		{
			const int32 StartIndex = FloatsPerInstance * SharedData->WriteIterator + StartFloatIndex;

			ensure(SharedData->StaticMeshInstanceCustomFloats.Num() >= StartIndex + CustomFloats.Num());

			for (int32 CustomFloatIdx = 0; CustomFloatIdx < CustomFloats.Num(); CustomFloatIdx++)
			{
				SharedData->StaticMeshInstanceCustomFloats[StartIndex + CustomFloatIdx] = CustomFloats[CustomFloatIdx];
			}
			SharedData->WriteIterator++;
		}
	}
}
