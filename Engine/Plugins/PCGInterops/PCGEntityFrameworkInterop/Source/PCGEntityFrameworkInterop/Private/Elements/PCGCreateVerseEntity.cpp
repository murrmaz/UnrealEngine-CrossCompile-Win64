// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Elements/PCGCreateVerseEntity.h"

#include "PCGEntityManagedResource.h"
#include "Helpers/PCGEntityChangeOrigin.h"
#include "Helpers/PCGEntityHelpers.h"

#include "PCGComponent.h"
#include "PCGContext.h"
#include "PCGCrc.h"
#include "PCGElement.h"
#include "PCGManagedResource.h"
#include "PCGParamData.h"

#include "LevelEntity.h"
#include "TransformEntityComponent.h"

#include UE_INLINE_GENERATED_CPP_BY_NAME(PCGCreateVerseEntity)

namespace PCGCreateVerseEntityConstants
{
	const FName EntityReferenceAttribute = TEXT("EntityReference");
}

TArray<FPCGPinProperties> UPCGCreateVerseEntity::InputPinProperties() const
{
	return TArray<FPCGPinProperties>();
}

TArray<FPCGPinProperties> UPCGCreateVerseEntity::OutputPinProperties() const
{
	TArray<FPCGPinProperties> PinProperties;
	PinProperties.Emplace(PCGPinConstants::DefaultOutputLabel, EPCGDataType::Param, false);

	return PinProperties;
}

FPCGElementPtr UPCGCreateVerseEntity::CreateElement() const
{
	return MakeShared<FPCGCreateVerseEntityElement>();
}

bool FPCGCreateVerseEntityElement::ExecuteInternal(FPCGContext* Context) const
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FPCGCreateVerseEntityElement::Execute);
	check(Context);
	check(IsInGameThread());

	if (!Context->ExecutionSource.IsValid())
	{
		return true;
	}

	// Early out if the entity isn't going to be consumed by something else
	if (Context->Node && !Context->Node->IsOutputPinConnected(PCGPinConstants::DefaultOutputLabel))
	{
		return true;
	}

	const UPCGCreateVerseEntity* Settings = Context->GetInputSettings<UPCGCreateVerseEntity>();
	check(Settings);

	// Shim to get level
	UWorld* World = Context->ExecutionSource->GetExecutionState().GetWorld();
	ULevel* Level = World ? World->GetCurrentLevel() : nullptr;
	UObject* ExecutionSourceObject = Context->ExecutionSource.GetWeakObjectPtr().Get();

#if WITH_EDITOR
	FPCGEntityChangeOriginScope ChangeOrigin(ExecutionSourceObject);
#endif

	if (!Level || !ExecutionSourceObject)
	{
		return true;
	}

	// @todo_pcg: get default root actor if needed
	TNotNull<ALevelEntity*> LevelEntityActor = ALevelEntity::GetOrCreateLevelEntityActor(Level);
	verse::entity* LevelEntity = LevelEntityActor->GetLevelEntity();
	verse::entity* ExecutionTargetEntity = Context->GetTypedExecutionTarget<verse::entity>();
	verse::entity* RootEntity = Cast<verse::entity>(Settings->RootEntity.Get());
	verse::entity* TargetEntity = RootEntity ? RootEntity : ExecutionTargetEntity ? ExecutionTargetEntity : LevelEntity;
	check(TargetEntity);

	// @todo_pcg: skip based on authority & whether this should be replicated
	// ...

	// @todo_pcg: check for entity reuse
	// ...

	UE::SceneGraphAPI::FBatchOperationScope BatchOperationScope(World);

	TSubclassOf<verse::entity> EntitySubclass = Settings->EntityClass.Get();
	UClass* ClassToSpawn = EntitySubclass != nullptr ? EntitySubclass.Get() : verse::entity::StaticClass();

	const FName EntityPrefix = Settings->EntityLabel.IsEmpty() ? ClassToSpawn->GetFName() : FName(Settings->EntityLabel);

	verse::entity* Entity = UE::SceneGraphAPI::ConstructEntity(TargetEntity, ClassToSpawn, EntityPrefix);
	if (!Entity)
	{
		// @todo_pcg: log error
		return true;
	}

	PCGEntityHelpers::ApplyReplicationSetting(Context->ExecutionSource.Get(), *World, *Entity);
	PCGEntityHelpers::ApplyTransientSetting(Context->ExecutionSource.Get(), *Entity);

	// Assign transform component
	{
		// Default PCG transform
		FTransform Transform = FTransform::Identity;

		// If there is an explicitly provided root entity, take its transform instead
		if (const verse::transform_component* RootTransformComponent = UE::SceneGraphAPI::GetRelevantTransformComponent(TargetEntity))
		{
			Transform = RootTransformComponent->GetGlobalFTransform();
		}

		// Finally, take the transform from the override if it has been provided
		if(Context->IsValueOverriden(GET_MEMBER_NAME_CHECKED(UPCGCreateVerseEntity, EntityPivot)))
		{
			Transform = Settings->EntityPivot;
		}

		// entity type (prefab) might already have a transform component
		verse::transform_component* TransformComponent = Entity->GetComponentByType<verse::transform_component>();
		if (!TransformComponent)
		{
			TransformComponent = UE::SceneGraphAPI::AddTransformComponent(Entity);
		}
		check(TransformComponent);

		// The level entity actor is spawned transient and only becomes save-able through this path.
		if (TargetEntity == LevelEntity)
		{
			LevelEntityActor->AddEntity(Entity);
		}
		else
		{
			UE::SceneGraphAPI::AddEntity(TargetEntity, Entity);
		}

		UE::SceneGraphAPI::SetGlobalTransformOnComponent(TransformComponent, Transform);
	}

	// Create resource
	UPCGManagedEntities* ManagedEntities = NewObject<UPCGManagedEntities>(ExecutionSourceObject);
	ManagedEntities->RootEntity = TSoftObjectPtr<UObject>(TargetEntity);
	ManagedEntities->GeneratedEntities.Emplace(Entity);

	FPCGManagedResourceContainerHelper ContainerHelper(Context->ExecutionSource.Get());
	if (ensure(ContainerHelper.IsValid()))
	{
		ContainerHelper.AddManagedResource(ManagedEntities);
	}

	// Create param data output with reference to entity
	FSoftObjectPath GeneratedActorPath(Entity);

	UPCGParamData* ParamData = NewObject<UPCGParamData>();
	check(ParamData);
	UPCGMetadata* Metadata = ParamData->MutableMetadata();
	check(Metadata);

	FPCGMetadataAttribute<FSoftObjectPath>* ActorPathAttribute = Metadata->CreateAttribute<FSoftObjectPath>(PCGCreateVerseEntityConstants::EntityReferenceAttribute, GeneratedActorPath, /*bAllowsInterpolation=*/false, /*bOverrideParent=*/false);
	check(ActorPathAttribute);
	Metadata->AddEntry();

	// Add param data to output and we're done
	Context->OutputData.TaggedData.Emplace_GetRef().Data = ParamData;
	return true;
}
