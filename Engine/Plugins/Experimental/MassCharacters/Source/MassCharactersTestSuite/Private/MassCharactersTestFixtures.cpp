// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "MassCharactersTestFixtures.h"

#if WITH_EDITOR && WITH_DEV_AUTOMATION_TESTS

#include "Animation/ReferenceSkeletonModifier.h"
#include "Engine/SkeletalMesh.h"
#include "Engine/World.h"
#include "InstanceDataTypes.h"
#include "Mass/Executor.h"
#include "Mass/ProcessingContext.h"
#include "Mass/Processor.h"
#include "MassCharacterSettings.h"
#include "MassCharacterSubsystem.h"
#include "MassEntityConfigAsset.h"
#include "MassEntitySubsystem.h"
#include "MassEntityTestWorld.h"
#include "MassNetClientSubsystem.h"
#include "MassNetProxy.h"
#include "MassNetServerSubsystem.h"
#include "MassRepresentationSubsystem.h"
#include "MassSkinnedMeshRepresentationTypes.h"
#include "ReferenceSkeleton.h"
#include "UObject/Package.h"

namespace UE::MassCharacters::Tests
{

const FName AttachBoneName("AttachBone");

namespace Private
{
	const FName TestWorldName = TEXT("MassCharactersTestWorld");

	bool IsClientNetMode(const ENetMode NetMode)
	{
		return NetMode == NM_Client || NetMode == NM_ListenServer;
	}

	bool IsServerNetMode(const ENetMode NetMode)
	{
		return NetMode == NM_DedicatedServer || NetMode == NM_ListenServer;
	}
}

FScopedCharacterEntityConfigsCleared::FScopedCharacterEntityConfigsCleared()
{
	UMassCharacterSettings* const Settings = GetMutableDefault<UMassCharacterSettings>();
	SavedConfigs = MoveTemp(Settings->CharacterEntityConfigsToRegister);
	Settings->CharacterEntityConfigsToRegister.Reset();
}

FScopedCharacterEntityConfigsCleared::~FScopedCharacterEntityConfigsCleared()
{
	GetMutableDefault<UMassCharacterSettings>()->CharacterEntityConfigsToRegister = MoveTemp(SavedConfigs);
}

bool FCharacterTestBase::SetUp()
{
	// Emplaced first, so TearDown restores the settings whichever check below fails.
	EntityConfigsGuard.Emplace();

	UE::Mass::Testing::FScopedTestWorld::FParams WorldParams;
	WorldParams.WorldName = Private::TestWorldName;
	WorldParams.NetMode = WorldNetMode;
	WorldParams.bCreatePhysicsScene = NeedsPhysicsScene();
	TestWorld.Emplace(WorldParams);
	World = TestWorld->GetWorld();
	AITEST_TRUE("The test world is expected to run in the requested net mode", World->GetNetMode() == WorldNetMode);

	UMassEntitySubsystem* const EntitySubsystem = World->GetSubsystem<UMassEntitySubsystem>();
	AITEST_NOT_NULL("The test world is expected to have an entity subsystem", EntitySubsystem);
	EntityManager = EntitySubsystem->GetMutableEntityManager().AsShared();

	CharacterSubsystem = World->GetSubsystem<UMassCharacterSubsystem>();
	AITEST_NOT_NULL("The test world is expected to have a character subsystem", CharacterSubsystem);

	// Unbound delegates would let every test on these paths pass without reaching the character subsystem.
	if (Private::IsClientNetMode(WorldNetMode))
	{
		ClientSubsystem = World->GetSubsystem<UMassNetClientSubsystem>();
		AITEST_NOT_NULL("A client world is expected to have a client net subsystem", ClientSubsystem);
		AITEST_TRUE("The character subsystem is expected to listen for applied object references"
			, ClientSubsystem->OnClientProxyObjectRefsApplied.IsBoundToObject(CharacterSubsystem));
		AITEST_TRUE("The character subsystem is expected to listen for attached proxies"
			, ClientSubsystem->OnClientProxyAttached.IsBoundToObject(CharacterSubsystem));
	}
	if (Private::IsServerNetMode(WorldNetMode))
	{
		ServerSubsystem = World->GetSubsystem<UMassNetServerSubsystem>();
		AITEST_NOT_NULL("A server world is expected to have a server net subsystem", ServerSubsystem);
		AITEST_TRUE("The character subsystem is expected to listen for allocated proxies"
			, ServerSubsystem->OnServerProxyAllocated.IsBoundToObject(CharacterSubsystem));
	}

	// Every test starts with an empty command buffer, so it can assert that nothing was deferred.
	FlushCommands();
	return true;
}

void FCharacterTestBase::TearDown()
{
	Processors.Reset();
	ServerSubsystem = nullptr;
	ClientSubsystem = nullptr;
	CharacterSubsystem = nullptr;
	EntityManager.Reset();

	World = nullptr;
	TestWorld.Reset();

	EntityConfigsGuard.Reset();
	FAITestBase::TearDown();
}

FMassEntityHandle FCharacterTestBase::CreateEntity(TConstArrayView<const UScriptStruct*> Types, TConstArrayView<FInstancedStruct> InitialFragments
	, const FMassArchetypeSharedFragmentValues& SharedFragments)
{
	TArray<const UScriptStruct*> ElementTypes(Types);
	for (const FInstancedStruct& Fragment : InitialFragments)
	{
		ElementTypes.AddUnique(Fragment.GetScriptStruct());
	}

	FMassArchetypeSharedFragmentValues SortedSharedFragments = SharedFragments;
	SortedSharedFragments.Sort();

	const int32 EntityCount = 1;
	TArray<FMassEntityHandle> Entities;
	const TSharedRef<FMassEntityManager::FEntityCreationContext> CreationContext = EntityManager->BatchCreateEntities(
		EntityManager->CreateArchetype(ElementTypes), SortedSharedFragments, EntityCount, Entities);
	const FMassEntityHandle Entity = Entities[0];
	for (const FInstancedStruct& Fragment : InitialFragments)
	{
		const UScriptStruct* const FragmentType = Fragment.GetScriptStruct();
		FragmentType->CopyScriptStruct(EntityManager->GetFragmentDataStruct(Entity, FragmentType).GetMemory(), Fragment.GetMemory());
	}
	return Entity;
}

UMassNetGenericProxy* FCharacterTestBase::MakeClientProxy(const FMassEntityHandle ClientEntity)
{
	if (ClientSubsystem == nullptr)
	{
		GetTestRunner().AddError(TEXT("MakeClientProxy needs a client world"));
		return nullptr;
	}
	UMassNetGenericProxy* const Proxy = NewAutoDestroyObject<UMassNetGenericProxy>(ClientSubsystem);
	Proxy->ClientEntityHandle = ClientEntity;
	return Proxy;
}

UMassNetGenericProxy* FCharacterTestBase::MakeServerProxy()
{
	if (ServerSubsystem == nullptr)
	{
		GetTestRunner().AddError(TEXT("MakeServerProxy needs a server world"));
		return nullptr;
	}
	return NewAutoDestroyObject<UMassNetGenericProxy>(ServerSubsystem);
}

bool FCharacterTestBase::BroadcastObjectRefsApplied(UMassNetGenericProxy* Proxy)
{
	if (ClientSubsystem == nullptr)
	{
		GetTestRunner().AddError(TEXT("BroadcastObjectRefsApplied needs a client world"));
		return false;
	}
	ClientSubsystem->OnClientProxyObjectRefsApplied.Broadcast(Proxy);
	return true;
}

bool FCharacterTestBase::RunProcessor(UMassProcessor* Processor, const float DeltaSeconds)
{
	if (Processor == nullptr)
	{
		GetTestRunner().AddError(TEXT("RunProcessor was given no processor"));
		return false;
	}
	FMassProcessingContext ProcessingContext(EntityManager, DeltaSeconds);
	UE::Mass::Executor::Run(*Processor, ProcessingContext);
	return true;
}

void FCharacterTestBase::AdvanceWorldTime(const double Seconds)
{
	World->TimeSeconds += Seconds;
	World->UnpausedTimeSeconds += Seconds;
	World->RealTimeSeconds += Seconds;
}

UWorld& FCharacterTestBase::GetWorld() const
{
	check(World);
	return *World;
}

bool FCharacterTestBase::CheckEntityValid(const FMassEntityHandle Entity) const
{
	if (EntityManager.IsValid() && EntityManager->IsEntityValid(Entity))
	{
		return true;
	}
	GetTestRunner().AddError(FString::Printf(TEXT("Entity %d is not a valid entity in the test world"), Entity.Index));
	return false;
}

USkeletalMesh* FCharacterTestBase::MakeTransientMeshWithBone(const FName BoneName)
{
	USkeletalMesh* const Mesh = NewAutoDestroyObject<USkeletalMesh>();
	{
		FReferenceSkeletonModifier Modifier(Mesh->GetRefSkeleton(), nullptr);
		Modifier.Add(FMeshBoneInfo(BoneName, BoneName.ToString(), INDEX_NONE), FTransform::Identity);
	}
	Mesh->CalculateInvRefMatrices();
	return Mesh;
}

FMassInstancedSkinnedMeshComponentSharedData* FCharacterTestBase::FindDescMeshSharedData(const FSkinnedMeshInstanceVisualizationDescHandle Handle,
	const int32 MeshIndex) const
{
	if (!Handle.IsValid() || CharacterSubsystem == nullptr)
	{
		return nullptr;
	}
	FMassInstancedSkinnedMeshInfoArrayView MeshInfos = CharacterSubsystem->GetMutableInstancedSkinnedMeshInfos();
	if (!MeshInfos.IsValidIndex(Handle.ToIndex()))
	{
		return nullptr;
	}
	FMassLODInstancedSkinnedMeshSignificanceRange* const Range = MeshInfos[Handle.ToIndex()].GetLODSignificanceRange(VisibleLODSignificance);
	if (Range == nullptr || Range->InstancedSkinnedMeshSharedDataPtr == nullptr)
	{
		return nullptr;
	}
	const int32 RefIndex = Range->SourceDescMeshIndices.IndexOfByKey(MeshIndex);
	return Range->SkinnedMeshComponentRefs.IsValidIndex(RefIndex)
		? Range->InstancedSkinnedMeshSharedDataPtr->Find(Range->SkinnedMeshComponentRefs[RefIndex])
		: nullptr;
}

FPrimitiveInstanceId FCharacterTestBase::FindInstanceId(const FSkinnedMeshInstanceVisualizationDescHandle Handle, const int32 MeshIndex,
	const FMassEntityHandle Entity) const
{
	const FMassInstancedSkinnedMeshComponentSharedData* const SharedData = FindDescMeshSharedData(Handle, MeshIndex);
	const FPrimitiveInstanceId* const InstanceId = SharedData ? SharedData->GetEntityToPrimitiveIdMap().Find(Entity) : nullptr;
	return InstanceId ? *InstanceId : FPrimitiveInstanceId();
}

bool FCharacterTestBase::NeedsPhysicsScene() const
{
	return Private::IsServerNetMode(WorldNetMode);
}

void FCharacterTestBase::FlushCommands()
{
	EntityManager->FlushCommands();
}

bool FCharacterTestBase::HasPendingCommands() const
{
	return EntityManager->Defer().HasPendingCommands();
}

UMassProcessor* FCharacterTestBase::GetProcessor(UClass* const ProcessorClass)
{
	UMassProcessor* const Processor = GetOrCreateProcessor(ProcessorClass);
	if (Processor == nullptr)
	{
		GetTestRunner().AddError(FString::Printf(TEXT("Could not create processor %s"), *GetNameSafe(ProcessorClass)));
	}
	return Processor;
}

UMassProcessor* FCharacterTestBase::GetOrCreateProcessor(UClass* ProcessorClass)
{
	if (World == nullptr || !EntityManager.IsValid() || ProcessorClass == nullptr || !ProcessorClass->IsChildOf<UMassProcessor>())
	{
		return nullptr;
	}

	for (UMassProcessor* const Processor : Processors)
	{
		if (Processor->GetClass() == ProcessorClass)
		{
			return Processor;
		}
	}

	UMassProcessor* const Processor = NewObject<UMassProcessor>(GetTransientPackage(), ProcessorClass);
	AddAutoDestroyObject(*Processor);
	Processor->CallInitialize(World, EntityManager.ToSharedRef());
	Processors.Add(Processor);
	return Processor;
}

} // namespace UE::MassCharacters::Tests

#endif // WITH_EDITOR && WITH_DEV_AUTOMATION_TESTS
