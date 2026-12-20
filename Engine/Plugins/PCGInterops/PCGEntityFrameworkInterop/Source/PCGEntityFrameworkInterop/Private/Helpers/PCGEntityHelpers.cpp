// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.
#include "Helpers/PCGEntityHelpers.h"

#include "PCGGraphExecutionStateInterface.h"

#include "Assets/AssetTypes.h"
#include "Engine/StaticMesh.h"
#include "Engine/World.h"
#include "Entity.h"
#include "ReplicationEntityComponent.h"
#include "MeshEntityComponent.h"
#include "SimulationEntity.h"
#include "EntityTagFunctions.h"
#include "Tag.h"
#include "VerseTagTypeInfoContainer.h"

#if WITH_EDITOR
#include "AssetRegistry/AssetData.h"
#include "Components/AssetComponentHelpers.h"
#include "Helpers/PCGEntityOverride.h"
#include "UObject/TopLevelAssetPath.h"
#else
#include "UObject/UObjectHash.h"
#endif // WITH_EDITOR

namespace PCGEntityHelpers
{
	verse::entity* GetEntity(const IPCGGraphExecutionSource* InExecutionSource)
	{
		return InExecutionSource ? InExecutionSource->GetExecutionState().GetTypedTarget<verse::entity>() : nullptr;
	}

	verse::simulation_entity* GetSimulationEntity(const IPCGGraphExecutionSource* InExecutionSource)
	{
		check(InExecutionSource);

		if (verse::entity* Entity = GetEntity(InExecutionSource))
		{
			return ASimulationEntity::GetSimulationEntity(Entity);
		}
		else if (UWorld* World = InExecutionSource->GetExecutionState().GetWorld())
		{
			return ASimulationEntity::GetRootSimulationEntity(World);
		}

		return nullptr;
	}

	TArray<TNonNullPtr<verse::entity>> FindEntitiesByTag(const IPCGGraphExecutionSource* InExecutionSource, const FVerseTagTypeInfoContainer& InTags)
	{
		if (InTags.Num() <= 0)
		{
			return {};
		}

		verse::simulation_entity* SimulationEntity = GetSimulationEntity(InExecutionSource);
		if (!SimulationEntity)
		{
			return {};
		}

		// Build first tag list
		auto It = InTags.CreateTypeInfoIterator();
		TArray<TNonNullPtr<verse::entity>> Candidates = verse::EntityTagFunctions::FindDescendantEntitiesWithTag(SimulationEntity, It->GetInternalType().Get());
		++It;

		// If we only have one tag or no entities return Candidates directly
		if (!It || Candidates.IsEmpty())
		{
			return Candidates;
		}

		TSet<TNonNullPtr<verse::entity>> CandidateSet(Candidates);
		
		// Create an intersection for all tags
		do
		{
			TSet<TNonNullPtr<verse::entity>> LastCandidates = MoveTemp(CandidateSet);
			Candidates = verse::EntityTagFunctions::FindDescendantEntitiesWithTag(SimulationEntity, It->GetInternalType().Get());

			for (const auto& Candidate : Candidates)
			{
				if (LastCandidates.Contains(Candidate))
				{
					CandidateSet.Add(Candidate);
				}
			}

			++It;
		}
		while (It && !CandidateSet.IsEmpty());
		
		return CandidateSet.Array();
	}

	TSubclassOf<verse::mesh_component> FindMeshComponentClassForMesh(const UStaticMesh* InMesh)
	{
		if (!InMesh)
		{
			return nullptr;
		}

#if WITH_EDITOR
		const FAssetData MeshAssetData{ InMesh };
		TSubclassOf<verse::component> MeshComponentClass = FAssetComponentHelpers::FindAssetComponentChildClassForAssetData(MeshAssetData);

		if (IsValid(MeshComponentClass.Get()) == false)
		{
			const FTopLevelAssetPath MeshTopLevelAssetPath{ InMesh };
			MeshComponentClass = FAssetComponentHelpers::FindAssetComponentChildClassForAssetPath(MeshTopLevelAssetPath);
		}

		if (IsValid(MeshComponentClass.Get()))
		{
			return MeshComponentClass.Get();
		}
#else
		// The asset component helpers are editor-only: match the mesh of the loaded generated classes' defaults, as they do.
		TArray<UClass*> MeshComponentClasses;
		GetDerivedClasses(verse::mesh_component::StaticClass(), MeshComponentClasses);
		const FSoftObjectPath MeshPath(InMesh);
		for (UClass* MeshComponentClass : MeshComponentClasses)
		{
			verse::mesh_component* MeshComponent = CastChecked<verse::mesh_component>(MeshComponentClass->GetDefaultObject());
			if (MeshComponent->Mesh.Get().IsInitialized() && MeshComponent->Mesh->GetSoftObjectPtr().ToSoftObjectPath() == MeshPath)
			{
				return MeshComponentClass;
			}
		}
#endif // WITH_EDITOR

		return nullptr;
	}

	TArray<TNonNullPtr<verse::entity>> AddConstructedEntitiesForWorld(const IPCGGraphExecutionSource* InExecutionSource, const UWorld& World, TNotNull<verse::entity*> ParentEntity, TConstArrayView<TNonNullPtr<verse::entity>> Entities)
	{
		for (const TNonNullPtr<verse::entity>& Entity : Entities)
		{
			ApplyReplicationSetting(InExecutionSource, World, *Entity);
			ApplyTransientSetting(InExecutionSource, *Entity);
		}

#if WITH_EDITOR
		if (!World.IsGameWorld())
		{
			return AddConstructedEntities(ParentEntity, Entities);
		}
#endif // WITH_EDITOR

		TArray<TNonNullPtr<verse::entity>> AddedEntities;
		AddedEntities.Reserve(Entities.Num());
		for (const TNonNullPtr<verse::entity>& Entity : Entities)
		{
			if (UE::SceneGraphAPI::AddEntity(ParentEntity, Entity.Get()))
			{
				AddedEntities.Add(Entity);
			}
		}
		return AddedEntities;
	}

	void ApplyReplicationSetting(const IPCGGraphExecutionSource* InExecutionSource, const UWorld& World, verse::entity& InEntity)
	{
		if (!World.IsGameWorld())
		{
			return;
		}

PRAGMA_DISABLE_EXPERIMENTAL_WARNINGS
		const bool bShouldReplicate = !World.IsNetMode(NM_Client) && (!InExecutionSource || InExecutionSource->GetExecutionState().ShouldGeneratedOutputBeReplicated());
PRAGMA_ENABLE_EXPERIMENTAL_WARNINGS
		if (!bShouldReplicate)
		{
			if (verse::replication_component* ReplicationComponent = UE::SceneGraphAPI::GetOrCreateTransientComponentByType<verse::replication_component>(&InEntity))
			{
				ReplicationComponent->SetReplicationEnabled(false);
			}
		}
	}

	void ApplyTransientSetting(const IPCGGraphExecutionSource* InExecutionSource, verse::entity& InEntity)
	{
		if (InExecutionSource && InExecutionSource->GetExecutionState().IsInPreviewMode())
		{
			InEntity.SetFlags(RF_Transient);
		}
	}
}