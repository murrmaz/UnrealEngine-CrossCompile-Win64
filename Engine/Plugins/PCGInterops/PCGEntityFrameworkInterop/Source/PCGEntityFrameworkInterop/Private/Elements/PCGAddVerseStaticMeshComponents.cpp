// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Elements/PCGAddVerseStaticMeshComponents.h"

#include "PCGEntityManagedResource.h"
#include "Helpers/PCGEntityChangeOrigin.h"
#include "Helpers/PCGEntityHelpers.h"

#include "PCGCommon.h"
#include "PCGComponent.h"
#include "PCGContext.h"
#include "PCGCrc.h"
#include "PCGElement.h"
#include "PCGManagedResource.h"
#include "Data/PCGBasePointData.h"
#include "Metadata/Accessors/PCGAttributeAccessorHelpers.h"

#include "Assets/AssetTypes.h"
#include "TransformEntityComponent.h"
#include "Components/StaticMeshComponent.h"
#include "Engine/StaticMesh.h"
#include "MeshEntityComponent.h"
#include "UObject/Class.h"

#include "UObject/OverrideEventHelper.h"

#include UE_INLINE_GENERATED_CPP_BY_NAME(PCGAddVerseStaticMeshComponents)

FPCGElementPtr UPCGAddVerseStaticMeshComponent::CreateElement() const
{
	return MakeShared<FPCGAddVerseStaticMeshComponentElement>();
}

bool FPCGAddVerseStaticMeshComponentElement::ExecuteInternal(FPCGContext* Context) const
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FPCGAddVerseStaticMeshComponentElement::Execute);

	check(Context);
	check(IsInGameThread());

	const UPCGAddVerseStaticMeshComponent* Settings = Context->GetInputSettings<UPCGAddVerseStaticMeshComponent>();
	check(Settings);

	if (!Context->ExecutionSource.IsValid())
	{
		return true;
	}

	UWorld* World = Context->ExecutionSource->GetExecutionState().GetWorld();
	UObject* ExecutionSourceObject = Context->ExecutionSource.GetWeakObjectPtr().Get();
	
#if WITH_EDITOR
	FPCGEntityChangeOriginScope ChangeOrigin(ExecutionSourceObject);
#endif

	if (!World || !ExecutionSourceObject)
	{
		return true;
	}

	verse::entity* ExecutionTargetEntity = Context->GetTypedExecutionTarget<verse::entity>();
	verse::entity* RootEntity = Cast<verse::entity>(Settings->RootEntity.Get());
	verse::entity* TargetEntity = RootEntity ? RootEntity : ExecutionTargetEntity;

	// Never parent directly to the level entity: with One File Per Entity, each direct child becomes its own package.
	if (!TargetEntity || TargetEntity->IsRootEntity())
	{
		PCGLog::LogErrorOnGraph(NSLOCTEXT("PCGAddVerseStaticMeshComponent", "MissingTargetEntity", "A target entity is required: override Root Entity with an entity reference (e.g. from a Create Target Entity node). Entities cannot be added directly to the level entity."), Context);
		return true;
	}

	UE::SceneGraphAPI::FBatchOperationScope BatchOperationScope(World);

	TArray<FSoftObjectPath> StaticMeshPaths;
	TMap<FSoftObjectPath, TSubclassOf<verse::mesh_component>> StaticMeshes;

	// Create resource
	UPCGManagedEntities* ManagedEntities = NewObject<UPCGManagedEntities>(ExecutionSourceObject);
	ManagedEntities->RootEntity = TSoftObjectPtr<UObject>(TargetEntity);

	TArray<FPCGTaggedData> Inputs = Context->InputData.GetInputsByPin(PCGPinConstants::DefaultInputLabel);
	for (const FPCGTaggedData& Input : Inputs)
	{
		const UPCGBasePointData* Data = Cast<UPCGBasePointData>(Input.Data);

		if (!Data)
		{
			continue;
		}

		const FPCGAttributePropertyInputSelector Selector = Settings->StaticMeshSelector.CopyAndFixLast(Data);
		
		StaticMeshPaths.Reset();

		if (!PCGAttributeAccessorHelpers::ExtractAllValues(Data, Selector, StaticMeshPaths, Context))
		{
			continue;
		}

		// Resolve all paths to their meshes.
		// @todo_pcg : preferably, we load async the meshes and we time-slice this.
		for (const FSoftObjectPath& StaticMeshPath : StaticMeshPaths)
		{
			if (!StaticMeshes.Contains(StaticMeshPath))
			{
				const UStaticMesh* StaticMesh = Cast<UStaticMesh>(StaticMeshPath.TryLoad());
				if (!StaticMesh && !Settings->bMuteOnEmptyStaticMesh)
				{
					PCGLog::LogWarningOnGraph(FText::Format(NSLOCTEXT("PCGAddVerseStaticMeshComponent", "InvalidLoadedActorClass", "Invalid loaded static mesh from path '{0}'."), FText::FromString(StaticMeshPath.ToString())), Context);
				}

				const TSubclassOf<verse::mesh_component> MeshComponentClass = PCGEntityHelpers::FindMeshComponentClassForMesh(StaticMesh);
				if (!MeshComponentClass && StaticMesh)
				{
					PCGLog::LogWarningOnGraph(FText::Format(NSLOCTEXT("PCGAddVerseStaticMeshComponent", "InvalidAssetComponentClass", "Invalid asset compnent class from path '{0}'. Mesh might not have a corresponding verse class."), FText::FromString(StaticMeshPath.ToString())), Context);
				}

				StaticMeshes.Add(StaticMeshPath, MeshComponentClass);
			}
		}

		// For every point, if the subclass isn't invalid, create the instanced actor.
		TConstPCGValueRange<FTransform> PointTransforms = Data->GetConstTransformValueRange();
		if (PointTransforms.Num() != StaticMeshPaths.Num())
		{
			continue;
		}

		const FTransform ParentTransform = UE::SceneGraphAPI::GetGlobalFTransform(TargetEntity);
		
		TArray<TNonNullPtr<verse::entity>> Entities;
		Entities.Reserve(PointTransforms.Num());

		// See hack comment below
		const IConsoleVariable* IDOEnableCVar = IConsoleManager::Get().FindConsoleVariable(TEXT("IDO.Enable"));
		const bool bIsIDOEnabled = IDOEnableCVar ? IDOEnableCVar->GetBool() : true;

		for (int32 Index = 0; Index < PointTransforms.Num(); ++Index)
		{
			if (TSubclassOf<verse::mesh_component> MeshComponentClass = StaticMeshes[StaticMeshPaths[Index]])
			{
				const FTransform& GlobalTransform = PointTransforms[Index];
				const FTransform LocalTransform = GlobalTransform.GetRelativeTransform(ParentTransform);

				// Create an empty verse entity
				if (verse::entity* Entity = UE::SceneGraphAPI::ConstructEntity(TargetEntity, verse::entity::StaticClass()))
				{
					PCGEntityHelpers::ApplyReplicationSetting(Context->ExecutionSource.Get(), *World, *Entity);
					PCGEntityHelpers::ApplyTransientSetting(Context->ExecutionSource.Get(), *Entity);

					if (ManagedEntities)
					{
						ManagedEntities->GeneratedEntities.Emplace(Entity);
					}

					// Add a transform component to it.
					verse::transform_component* TransformComponent = UE::SceneGraphAPI::AddTransformComponent(Entity);
					check(TransformComponent);

					// Add a static mesh component to it.
					// Implementation note: lifted off elsewhere
					verse::mesh_component* MeshComponent = UE::SceneGraphAPI::CreateComponent<verse::mesh_component>(Entity, MeshComponentClass.Get());
					check(MeshComponent);

					UE::SceneGraphAPI::SetLocalTransformOnComponent(TransformComponent, LocalTransform);

					// Set mesh properties
					MeshComponent->SetCollidable(Eaccessor{}, Settings->bCollidable);
					MeshComponent->SetQueryable(Eaccessor{}, Settings->bQueryable);
					MeshComponent->SetIsVisible(Eaccessor{}, Settings->bVisible);
					MeshComponent->SetHiddenInGame(Settings->bHiddenInGame);
					MeshComponent->SetCastShadow(Settings->bCastShadow);
					MeshComponent->SetCastShadowAsTwoSided(Settings->bCastShadowAsTwoSided);
					MeshComponent->SetCastHiddenShadow(Settings->bCastHiddenShadow);
					MeshComponent->SetAffectDynamicIndirectLighting(Settings->bAffectDynamicIndirectLighting);
					MeshComponent->SetAffectIndirectLightingWhileHidden(Settings->bAffectIndirectLightingWhileHidden);
					MeshComponent->SetReceivesDecals(Settings->bReceivesDecals);
					MeshComponent->SetTranslucencySortPriority(Settings->TranslucencySortPriority);
					MeshComponent->SetNeverDistanceCull(Settings->bNeverDistanceCull);

					if (bIsIDOEnabled)
					{
						UE::SceneGraphAPI::AddEntity(TargetEntity, Entity);
					}
					else
					{
						Entities.Add(Entity);
					}
				}
			}
		}

		// Temporary hack to override TargetEntity.OwnedEntities
		{
			FProperty* OwnedEntitiesArrayProperty = UBaseEntity::StaticClass()->FindPropertyByName(TEXT("OwnedEntities"));
			checkf(OwnedEntitiesArrayProperty, TEXT("Expecting to have an array property"));

			FEditPropertyChain Chain;
			Chain.AddTail(OwnedEntitiesArrayProperty);

			if (!Chain.GetActiveMemberNode())
			{
				verifyf(Chain.SetActiveMemberPropertyNode(OwnedEntitiesArrayProperty), TEXT("Expecting the property to be in the chain already"));
			}

			UE::SendOverridePropertyEvent(TargetEntity, FPropertyChangedEvent(OwnedEntitiesArrayProperty), Chain);
		}

		TargetEntity->AddEntities(Entities);
	}
	// Add resource to component
	if (ManagedEntities)
	{
		FPCGManagedResourceContainerHelper ContainerHelper(Context->ExecutionSource.Get());
		if (ensure(ContainerHelper.IsValid()))
		{
			ContainerHelper.AddManagedResource(ManagedEntities);
		}
	}

	// @todo_pcg: Write to output data

	return true;
}
