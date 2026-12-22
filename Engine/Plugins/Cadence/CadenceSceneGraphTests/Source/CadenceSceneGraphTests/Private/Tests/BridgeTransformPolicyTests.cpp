// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "ActorEntitySubsystem.h"
#include "ActorEntityComponent.h"
#include "Cadence/CadenceSubsystem.h"
#include "Cadence/CadenceStateCacheSubsystem.h"
#include "CadenceTestWorlds.h"
#include "Components/ComponentLifecycle.h"
#include "Components/SceneComponent.h"
#include "Entity.h"
#include "EntityTestUtils.h"
#include "Engine/Engine.h"
#include "Engine/World.h"
#include "GameFramework/Character.h"
#include "GameFramework/CharacterMovementComponent.h"
#include "GameFramework/PlayerController.h"
#include "HAL/IConsoleManager.h"
#include "Interfaces/MovementBaseInterface.h"
#include "IVersePredictsModule.h"
#include "KeyframedMovementComponent.h"
#include "Misc/AutomationTest.h"
#include "Misc/ScopeExit.h"
#include "Net/ReplicatedMovementHandler.h"
#include "PredictsTransformProbe.h"
#include "ReplicationEntityComponent.h"
#include "Serialization/MemoryReader.h"
#include "SimulationEntity.h"
#include "TagComponent.h"
#include "Templates/UnrealTemplate.h"
#include "Tests/EnsureScope.h"
#include "Tests/NetTestHelpers.h"
#include "TransformEntityComponent.h"
#include "UObject/UnrealType.h"
#include "UObject/GarbageCollection.h"
#include "UObject/StrongObjectPtr.h"

#if WITH_EDITOR && WITH_AUTOMATION_WORKER

#include "Editor/Transactor.h"

namespace CadenceSceneGraphTests
{

namespace
{
	struct FTrackingMovementHandler : IReplicatedMovementHandler
	{
		FTrackingMovementHandler(IReplicatedMovementHandler& InForward, const UObject* InTarget = nullptr)
			: Forward(InForward), Target(InTarget)
		{
		}

		virtual int32 GetReplicatedServerFrame(const UObject* Replicated) const override
		{
			return Forward.GetReplicatedServerFrame(Replicated);
		}

		virtual int32 GetCurrentReplicatedServerFrame() const override
		{
			return Forward.GetCurrentReplicatedServerFrame();
		}

		virtual bool TryConsumeReplicatedMovement(EChannel Channel, UObject* Replicated, int32 ServerFrame, const FVector& Location, const FQuat& Rotation,
			const FVector* Scale, const FVector* LinearVelocity, const FVector* AngularVelocity, const bool* bSleeping, const bool* bSimulatingPhysics) override
		{
			return Forward.TryConsumeReplicatedMovement(Channel, Replicated, ServerFrame, Location, Rotation, Scale, LinearVelocity, AngularVelocity, bSleeping, bSimulatingPhysics);
		}

		virtual uint32 TrackPredictedState(UObject* Replicated, EPredictedAccess Access) override
		{
			if (OnAccess)
			{
				OnAccess(Replicated, Access);
			}
			if (Replicated == Target)
			{
				if (Access == EPredictedAccess::Write || Access == EPredictedAccess::Add)
				{
					++Writes;
				}
				else if (Access == EPredictedAccess::Read)
				{
					++Reads;
				}
			}
			return Forward.TrackPredictedState(Replicated, Access);
		}

		IReplicatedMovementHandler& Forward;
		const UObject* Target;
		TFunction<void(UObject*, EPredictedAccess)> OnAccess;
		int32 Writes = 0;
		int32 Reads = 0;
	};

	template <uint8 Index>
	struct TBindCallbackBridge : TActorEntityBridge<verse::transform_component>
	{
		static TFunction<void(UActorEntityComponent&)>& GetBindCallback()
		{
			static TFunction<void(UActorEntityComponent&)> Callback;
			return Callback;
		}

		virtual void Bind() override
		{
			if (UActorEntityComponent* Component = ActorEntityComponent.Get(); Component && GetBindCallback())
			{
				GetBindCallback()(*Component);
			}
		}
	};

	struct FActorEntitySubsystemTestAccess : UActorEntitySubsystem
	{
		static bool ContainsMapping(const UActorEntitySubsystem& Subsystem, verse::entity* Entity)
		{
			// Form the inherited protected member pointer here; the subsystem remains its real type, with no test-only production accessor.
			const auto MapMember = &FActorEntitySubsystemTestAccess::ActorEntityToComponentMap;
			return (Subsystem.*MapMember).Contains(Entity);
		}
	};
}

// A separate probe entity keeps its own predicted transform out of the bridge under test.
BEGIN_DEFINE_CADENCE_SPEC(FBridgeTransformPolicyTests, UE::Cadence::Tests::FSpecBase, "Cadence.SceneGraph.TransformBridgePolicy", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

	FSetupEntityNetTests SetupNetTests;
	ACharacter* ServerCharacter = nullptr;
	ACharacter* ClientCharacter = nullptr;
	verse::entity* ServerProbeEntity = nullptr;
	verse::predicts_transform_probe* ClientProbe = nullptr;
	verse::transform_component* ClientTransform = nullptr;
	int32 ReadOverride = -1;
	int32 WriteOverride = -1;
	/** What the probe's handler finds on the character root's transform as it starts: forward by frame, and in resimulated runs in order. */
	TMap<uint64, FVector> ProbeForwardPoses;
	TArray<TPair<uint64, FVector>> ProbeResimPoses;
	struct FSavedRules
	{
		TWeakObjectPtr<UActorEntitySubsystem> Subsystem;
		TArray<FActorEntityInteropRules> Rules;
	};
	TArray<FSavedRules> SavedRules;

	// The character root these specs bridge through would otherwise follow its own pawn read policy instead of the bridge policies under test.
	virtual void BeforeEachModeTest() override
	{
		Fixture.CVars.SetInt(TEXT("SceneGraph.Predicts.PawnTransformRead"), -1);
	}

	bool SetRule(UWorld* World, bool bExcludeTransform = false)
	{
		UActorEntitySubsystem* Subsystem = UActorEntitySubsystem::Get(World);
		if (!TestNotNull(TEXT("ActorEntity subsystem"), Subsystem))
		{
			return false;
		}
		FArrayProperty* Property = FindFProperty<FArrayProperty>(Subsystem->GetClass(), TEXT("ActorEntityRules"));
		if (!Property)
		{
			AddError(TEXT("ActorEntityRules array property was not found"));
			return false;
		}
		FStructProperty* Inner = Property ? CastField<FStructProperty>(Property->Inner) : nullptr;
		if (!TestTrue(TEXT("reflected actor interop rules match fixture type"), Inner && Inner->Struct->GetFName() == TEXT("ActorEntityInteropRules") && Inner->Struct->GetStructureSize() == sizeof(FActorEntityInteropRules)))
		{
			return false;
		}
		TArray<FActorEntityInteropRules>& Rules = *Property->ContainerPtrToValuePtr<TArray<FActorEntityInteropRules>>(Subsystem);
		if (!SavedRules.ContainsByPredicate([Subsystem](const FSavedRules& Saved) { return Saved.Subsystem.Get() == Subsystem; }))
		{
			SavedRules.Add({Subsystem, Rules});
		}
		Rules.RemoveAll([](const FActorEntityInteropRules& Rule)
		{
			return Rule.ActorClass.Get() == ACharacter::StaticClass();
		});
		FActorEntityInteropRules Rule;
		Rule.ActorClass = ACharacter::StaticClass();
		Rule.ActorEntityConsidered = EConsideredForActorEntityInterop::Partial;
		Rule.RestrictedEntityComponents.Add(verse::tag_component::StaticClass());
		if (bExcludeTransform)
		{
			Rule.RestrictedEntityComponents.Add(verse::transform_component::StaticClass());
		}
		Rule.SubEntitiesConsidered = EConsideredForActorEntityInterop::No;
		Rule.bEnableEntityReplication = true;
		Rule.bDisableRootEntityTransformReplication = true;
		Rule.PredictsTransformBridgeReadPolicy = ReadOverride;
		Rule.PredictsTransformBridgeWritePolicy = WriteOverride;
		Rules.Insert(MoveTemp(Rule), 0);
		return true;
	}

	bool SetUpWorlds()
	{
		Fixture.CVars.SetInt(TEXT("ActorEntity.Enabled"), 1);
		Fixture.CVars.SetInt(TEXT("ActorEntity.TransformBridge.AllowEntityToActorOnClient"), 0);
		Fixture.CVars.SetInt(TEXT("Verse.Predicts.Enabled"), 1);
		SetupNetTests.SetReplicationSystem(EReplicationSystem::Iris);
		SetupNetTests.BeforeEach();
		UE::Cadence::Tests::FFixtureOptions Options = FixtureOptions();
		Options.OnWorldsCreated = [this](UE::Net::FTestWorlds& Worlds)
		{
			SetupNetTests.OnTestWorldCreated(Worlds);
			/** After the mode defaults, before the first network tick: the policy specs run with the physics resim left to physics; predicts, replication and state-cache tracking stay on. */
			Fixture.CVars.SetInt(TEXT("cadence.CoupledPhysics"), 0);
		};
		if (!Fixture.SetUp(*this, Options) || !SetRule(Fixture.ServerContext.World) || !SetRule(Fixture.ClientContext.World))
		{
			return false;
		}
		{
			UE::Cadence::Tests::FScopedGWorld Scope(Fixture.ServerContext.World);
			FActorSpawnParameters Params;
			Params.SpawnCollisionHandlingOverride = ESpawnActorCollisionHandlingMethod::AlwaysSpawn;
			ServerCharacter = Fixture.ServerContext.World->SpawnActor<ACharacter>(ACharacter::StaticClass(), FVector(100.0, 200.0, 1000.0), FRotator::ZeroRotator, Params);
			APlayerController* Controller = Fixture.TestWorld->GetServerPlayerControllerOfClient(Fixture.ClientId);
			verse::simulation_entity* Sim = ASimulationEntity::GetSimulationEntity(Fixture.ServerContext.World, Fixture.ServerContext.World->PersistentLevel);
			if (!TestTrue(TEXT("server character, controller and simulation exist"), ServerCharacter && Controller && Sim))
			{
				return false;
			}
			Controller->Possess(ServerCharacter);
			ServerCharacter->GetCharacterMovement()->SetMovementMode(MOVE_Flying);
			if (!TestNotNull(TEXT("server character has bound entity"), UActorEntitySubsystem::Get(Fixture.ServerContext.World)->FindEntityForActor(ServerCharacter)))
			{
				return false;
			}
			ServerProbeEntity = FEntityAutomationAccess::CreateEntity(Sim);
			if (!TestNotNull(TEXT("probe entity"), ServerProbeEntity))
			{
				return false;
			}
			UE::SceneGraphAPI::GetOrCreateTransientComponentByType<verse::replication_component>(ServerProbeEntity);
			ServerProbeEntity->CreateComponentNative<verse::predicts_transform_probe>();
		}
		if (!TestTrue(TEXT("Cadence engaged on both sides"), Fixture.TickUntilEngaged()))
		{
			return false;
		}
		for (int32 Tick = 0; Tick < 600; ++Tick)
		{
			Fixture.Tick();
			ClientCharacter = Fixture.TestWorld->FindReplicatedObjectOnClient(ServerCharacter, Fixture.ClientId);
			verse::entity* ProbeEntity = Fixture.TestWorld->FindReplicatedObjectOnClient(ServerProbeEntity, Fixture.ClientId);
			UActorEntitySubsystem* Subsystem = UActorEntitySubsystem::Get(Fixture.ClientContext.World);
			verse::entity* CharacterEntity = ClientCharacter && Subsystem ? Subsystem->FindEntityForActor(ClientCharacter, false) : nullptr;
			ClientTransform = CharacterEntity ? CharacterEntity->GetComponentByType<verse::transform_component>() : nullptr;
			ClientProbe = ProbeEntity ? ProbeEntity->GetComponentByType<verse::predicts_transform_probe>() : nullptr;
			if (ClientTransform && ClientProbe && ClientCharacter->GetLocalRole() == ROLE_AutonomousProxy)
			{
				return true;
			}
		}
		return TestTrue(TEXT("autonomous character, bridge and probe replicated"), false);
	}

	/** The poses the resimulated runs of Frame read, from run FirstRun on, and every run from there as text. */
	void ReadResimRunsOf(uint64 Frame, int32 FirstRun, TArray<FVector>& OutPoses, FString& OutRuns) const
	{
		for (int32 Index = FirstRun; Index < ProbeResimPoses.Num(); ++Index)
		{
			OutRuns += FString::Printf(TEXT(" %llu:%.2f"), static_cast<unsigned long long>(ProbeResimPoses[Index].Key), ProbeResimPoses[Index].Value.X);
			if (ProbeResimPoses[Index].Key == Frame)
			{
				OutPoses.Add(ProbeResimPoses[Index].Value);
			}
		}
	}

	verse::entity* CreateIsolatedClientEntity()
	{
		if (verse::simulation_entity* Sim = ASimulationEntity::GetSimulationEntity(Fixture.ClientContext.World, Fixture.ClientContext.World->PersistentLevel);
			TestNotNull(TEXT("client simulation for isolated target"), Sim))
		{
			return FEntityAutomationAccess::CreateEntity(Sim);
		}
		return nullptr;
	}

	TSharedPtr<FActorEntityBridge> CreateTransformBridge(AActor* Actor, verse::entity* Entity, UActorEntityComponent* Owner)
	{
		for (const UActorEntitySubsystem::FBridgeMappingInfo& Mapping : UActorEntitySubsystem::Get(Actor)->GetBridgeMappingInfo())
		{
			if (Mapping.EntityComponentClass.Get() == verse::transform_component::StaticClass() && Actor->IsA(Mapping.ActorObjectClass.Get()))
			{
				TSharedRef<FActorEntityBridge> Bridge = Mapping.FactoryFunction(Actor, Entity);
				Bridge->ActorEntityComponent = Owner;
				return Bridge;
			}
		}
		TestTrue(TEXT("registered transform bridge factory exists"), false);
		return nullptr;
	}

	bool RunInClientPredicts(TFunctionRef<void()> Action)
	{
		struct FRunState
		{
			bool bRan = false;
			bool bClientPredicts = false;
			bool bCompleted = false;
			uint64 InvocationSerial = 0;
			uint64 ActionInvocationSerial = 0;
			uint64 InvocationFrame = 0;
			bool bInvocationResimulating = false;
		};
		const TSharedRef<FRunState> State = MakeShared<FRunState>();
		ON_SCOPE_EXIT
		{
			ClientProbe->OnRunBegin = nullptr;
			ClientProbe->OnRunEnd = nullptr;
		};
		ClientProbe->OnRunBegin = [this, Action, State](uint64 Frame, bool bResimulating)
		{
			++State->InvocationSerial;
			if (!State->bRan)
			{
				State->bRan = true;
				State->ActionInvocationSerial = State->InvocationSerial;
				State->InvocationFrame = Frame;
				State->bInvocationResimulating = bResimulating;
				State->bClientPredicts = TestTrue(TEXT("callback runs in real client predicts"), VersePredicts().IsRunningInClientPredictsContext());
				if (State->bClientPredicts)
				{
					Action();
				}
			}
		};
		// A native callback can return after the VM aborts; only this invocation's Verse end proves it completed.
		ClientProbe->OnRunEnd = [State](uint64 Frame, bool bResimulating)
		{
			if (State->bRan && State->InvocationSerial == State->ActionInvocationSerial && Frame == State->InvocationFrame && bResimulating == State->bInvocationResimulating)
			{
				State->bCompleted = true;
			}
		};
		for (int32 Tick = 0; Tick < 120 && !State->bCompleted; ++Tick)
		{
			Fixture.Tick();
		}
		const bool bCallbackRan = TestTrue(TEXT("client predicted callback ran"), State->bRan);
		const bool bInvocationCompleted = TestTrue(TEXT("matching client predicted invocation completed"), State->bCompleted);
		return bCallbackRan && State->bClientPredicts && bInvocationCompleted;
	}

	bool CheckTransformAccess(verse::transform_component* Transform, int32 ExpectedReadPolicy, int32 ExpectedWritePolicy)
	{
		// Keep this helper to policies 0 through 2; aborts and runtime errors need separate end-of-handler assertions.
		if (!TestTrue(TEXT("native callback checks only policies 0 through 2"), ExpectedReadPolicy >= 0 && ExpectedReadPolicy <= 2
			&& ExpectedWritePolicy >= 0 && ExpectedWritePolicy <= 2))
		{
			return false;
		}
		return RunInClientPredicts([&, this]()
		{
			const FTransform Before = Transform->GetGlobalFTransformDirect();
			TestFalse(TEXT("target pose distinguishes an identity refusal"), Before.Equals(FTransform::Identity));
			const FTransform Read = Transform->GetGlobalFTransform();
			FTransform Requested = Before;
			Requested.AddToTranslation(FVector(75.0, 0.0, 0.0));
			Transform->SetGlobalFTransform(Requested);
			TestTrue(TEXT("read follows its strongest live binding policy"), Read.Equals(ExpectedReadPolicy < 2 ? Before : FTransform::Identity));
			TestTrue(TEXT("write independently follows its strongest live binding policy"), Transform->GetGlobalFTransformDirect().Equals(ExpectedWritePolicy < 2 ? Requested : Before));
		});
	}

	void TearDownWorlds()
	{
		if (ClientProbe)
		{
			ClientProbe->OnRunBegin = nullptr;
		}
		for (FSavedRules& Saved : SavedRules)
		{
			if (UActorEntitySubsystem* Subsystem = Saved.Subsystem.Get())
			{
				if (FArrayProperty* Property = FindFProperty<FArrayProperty>(Subsystem->GetClass(), TEXT("ActorEntityRules")))
				{
					*Property->ContainerPtrToValuePtr<TArray<FActorEntityInteropRules>>(Subsystem) = MoveTemp(Saved.Rules);
				}
			}
		}
		SavedRules.Reset();
		FEnsureScope IgnoreTeardown([](const FEnsureHandlerArgs& Args)
		{
			return FCStringAnsi::Strstr(Args.Expression, "IsServerWorld(GWorld)") != nullptr;
		});
		Fixture.TearDown();
		VersePredicts().ResetAllDataAndCallbacks();
		SetupNetTests.AfterEach();
		ServerCharacter = nullptr;
		ClientCharacter = nullptr;
		ServerProbeEntity = nullptr;
		ClientProbe = nullptr;
		ClientTransform = nullptr;
		ReadOverride = -1;
		WriteOverride = -1;
	}

END_DEFINE_CADENCE_SPEC(FBridgeTransformPolicyTests)

void FBridgeTransformPolicyTests::Define()
{
	AfterEach([this]()
	{
		TearDownWorlds();
	});
	DefineForEachCadenceMode([this]()
	{
		It("explicit access policies independently gate an unbridged keyframed entity", [this]()
		{
			if (!SetUpWorlds())
			{
				return;
			}
			UWorld* World = Fixture.ClientContext.World;
			UE::Cadence::Tests::FScopedGWorld Scope(World);
			TStrongObjectPtr<verse::entity> Target(CreateIsolatedClientEntity());
			if (!TestNotNull(TEXT("isolated client entity for keyframed movement"), Target.Get()))
			{
				return;
			}
			ON_SCOPE_EXIT
			{
				FEntityAutomationAccess::Shutdown(Target.Get(), World);
			};
			verse::keyframed_movement_component* Movement = Target->CreateComponentNative<verse::keyframed_movement_component>();
			verse::transform_component* Transform = Target->GetComponentByType<verse::transform_component>();
			UActorEntitySubsystem* Subsystem = UActorEntitySubsystem::Get(World);
			IReplicatedMovementHandler* Previous = World->GetReplicatedMovementHandler();
			if (!TestTrue(TEXT("real keyframed component initialized its entity transform"), Movement && Transform && Movement->GetEntity() == Target.Get())
				|| !TestNotNull(TEXT("client actor entity subsystem"), Subsystem)
				|| !TestNotNull(TEXT("real client movement handler for unbridged access"), Previous))
			{
				return;
			}
			AActor* MappedActor = nullptr;
			USceneComponent* MappedScene = nullptr;
			Subsystem->FindActorAndComponentForEntity(Target.Get(), MappedActor, MappedScene);
			if (!TestNull(TEXT("new simulation entity has no actor mapping"), MappedActor)
				|| !TestNull(TEXT("new simulation entity has no scene component mapping"), MappedScene))
			{
				return;
			}
			ON_SCOPE_EXIT
			{
				Transform->SetPredictsTransformAccessPolicies(UE::EPredictsTransformAccessPolicy::Default, UE::EPredictsTransformAccessPolicy::Default);
			};
			Fixture.CVars.SetInt(TEXT("SceneGraph.Predicts.TransformRead"), 0);
			Fixture.CVars.SetInt(TEXT("SceneGraph.Predicts.TransformWrite"), 0);
			Fixture.CVars.SetInt(TEXT("SceneGraph.Predicts.TransformBridgeRead"), 4);
			Fixture.CVars.SetInt(TEXT("SceneGraph.Predicts.TransformBridgeWrite"), 4);
			Transform->SetGlobalFTransform(FTransform(FRotator(0.0, 25.0, 0.0), FVector(350.0, 125.0, 75.0)));

			ReadOverride = 0;
			WriteOverride = 0;
			UActorEntityComponent* Owner = ClientCharacter->FindComponentByClass<UActorEntityComponent>();
			if (!TestNotNull(TEXT("actual owner for temporary keyframed entity bridge"), Owner) || !SetRule(World))
			{
				return;
			}
			TSharedPtr<FActorEntityBridge> Bridge = CreateTransformBridge(ClientCharacter, Target.Get(), Owner);
			if (!Bridge)
			{
				return;
			}
			ON_SCOPE_EXIT
			{
				Bridge->UnBind();
			};

			FTrackingMovementHandler Handler(*Previous, Transform);
			World->ClearReplicatedMovementHandler(Previous);
			World->SetReplicatedMovementHandler(&Handler);
			ON_SCOPE_EXIT
			{
				World->ClearReplicatedMovementHandler(&Handler);
				World->SetReplicatedMovementHandler(Previous);
			};
			const auto CheckAccess = [this, Transform, &Handler](bool bSkipRead, bool bSkipWrite, bool bPredicts)
			{
				TestEqual(TEXT("access uses the requested client predicts context"), VersePredicts().IsRunningInClientPredictsContext(), bPredicts);
				const FTransform Before = Transform->GetGlobalFTransformUntracked();
				TestFalse(TEXT("target pose distinguishes an identity refusal"), Before.Equals(FTransform::Identity));
				FTransform Requested = Before;
				Requested.AddToTranslation(FVector(75.0, 0.0, 0.0));
				Handler.Reads = 0;
				Handler.Writes = 0;
				const FTransform Read = Transform->GetGlobalFTransform();
				Transform->SetGlobalFTransform(Requested);
				TestTrue(TEXT("target read independently follows its access policy"), Read.Equals(bPredicts && bSkipRead ? FTransform::Identity : Before));
				TestTrue(TEXT("target write independently follows its access policy"), Transform->GetGlobalFTransformDirect().Equals(bPredicts && bSkipWrite ? Before : Requested));
				TestEqual(TEXT("only a permitted predicted read notifies the movement handler"), Handler.Reads, bPredicts && !bSkipRead ? 1 : 0);
				TestEqual(TEXT("only a permitted predicted write notifies the movement handler"), Handler.Writes, bPredicts && !bSkipWrite ? 1 : 0);
			};
			for (const bool bSkipRead : {true, false})
			{
				Transform->SetPredictsTransformAccessPolicies(
					bSkipRead ? UE::EPredictsTransformAccessPolicy::Skip : UE::EPredictsTransformAccessPolicy::Proceed,
					bSkipRead ? UE::EPredictsTransformAccessPolicy::Proceed : UE::EPredictsTransformAccessPolicy::Skip);
				AddExpectedMessagePlain(FString::Printf(TEXT("<predicts> code can't %s the transform of %s under its predicts access policy."),
					bSkipRead ? TEXT("read") : TEXT("write"), *GetNameSafe(Target.Get())), ELogVerbosity::Warning, EAutomationExpectedMessageFlags::Exact, 2);
				if (!RunInClientPredicts([&CheckAccess, bSkipRead]()
				{
					CheckAccess(bSkipRead, !bSkipRead, true);
				}))
				{
					return;
				}
				CheckAccess(bSkipRead, !bSkipRead, false);
				Bridge->Bind();
				if (!TestTrue(TEXT("factory bridged the same initialized keyframed transform"), Target->GetComponentByType<verse::transform_component>() == Transform
					&& Subsystem->IsTransformBridgedTo(*Transform, *ClientCharacter->GetRootComponent()))
					|| !RunInClientPredicts([&CheckAccess]()
					{
						CheckAccess(false, false, true);
					}))
				{
					return;
				}
				Bridge->UnBind();
				Bridge->UnBind();
				if (!TestTrue(TEXT("final release retains the same unbridged keyframed transform"), Target->GetComponentByType<verse::transform_component>() == Transform
					&& !Subsystem->IsTransformBridgedTo(*Transform, *ClientCharacter->GetRootComponent()))
					|| !RunInClientPredicts([&CheckAccess, bSkipRead]()
					{
						CheckAccess(bSkipRead, !bSkipRead, true);
					}))
				{
					return;
				}
				CheckAccess(bSkipRead, !bSkipRead, false);
			}
			Transform->SetPredictsTransformAccessPolicies(UE::EPredictsTransformAccessPolicy::Default, UE::EPredictsTransformAccessPolicy::Default);
			Bridge->Bind();
			Fixture.CVars.SetInt(TEXT("SceneGraph.Predicts.TransformRead"), 2);
			Bridge->UnBind();
			AddExpectedMessagePlain(FString::Printf(TEXT("<predicts> code can't read the native Scene Graph transform of %s."), *GetNameSafe(Target.Get())),
				ELogVerbosity::Warning, EAutomationExpectedMessageFlags::Exact, 1);
			if (!RunInClientPredicts([&CheckAccess]()
			{
				CheckAccess(true, false, true);
			}))
			{
				return;
			}
			Fixture.CVars.SetInt(TEXT("SceneGraph.Predicts.TransformRead"), 0);
			Fixture.CVars.SetInt(TEXT("SceneGraph.Predicts.TransformWrite"), 2);
			AddExpectedMessagePlain(FString::Printf(TEXT("<predicts> code can't write the native Scene Graph transform of %s."), *GetNameSafe(Target.Get())),
				ELogVerbosity::Warning, EAutomationExpectedMessageFlags::Exact, 1);
			if (!RunInClientPredicts([&CheckAccess]()
			{
				CheckAccess(false, true, true);
			}))
			{
				return;
			}
			Subsystem->FindActorAndComponentForEntity(Target.Get(), MappedActor, MappedScene);
			TestNull(TEXT("explicit policies did not create an actor mapping"), MappedActor);
			TestNull(TEXT("explicit policies did not create a scene component mapping"), MappedScene);
		});

		It("native policy governs writes after transform bridge release", [this]()
		{
			if (!SetUpWorlds())
			{
				return;
			}
			UE::Cadence::Tests::FScopedGWorld Scope(Fixture.ClientContext.World);
			UActorEntityComponent* Owner = ClientCharacter->FindComponentByClass<UActorEntityComponent>();
			verse::entity* Target = CreateIsolatedClientEntity();
			if (!TestTrue(TEXT("isolated target and actual owner exist"), Owner && Target && ClientCharacter->GetCharacterMovement()
				&& ClientCharacter->GetRootComponent() && ClientCharacter->GetCharacterMovement()->UpdatedComponent == ClientCharacter->GetRootComponent()))
			{
				return;
			}
			verse::transform_component* Transform = Target->CreateComponentNative<verse::transform_component>();
			const TPair<const TCHAR*, int32> Policies[] =
			{
				{TEXT("SceneGraph.Predicts.TransformRead"), 0},
				{TEXT("SceneGraph.Predicts.TransformWrite"), 0},
				{TEXT("SceneGraph.Predicts.TransformBridgeRead"), 4},
				{TEXT("SceneGraph.Predicts.TransformBridgeWrite"), 4}
			};
			for (const TPair<const TCHAR*, int32>& Policy : Policies)
			{
				Fixture.CVars.SetInt(Policy.Key, Policy.Value);
				const IConsoleVariable* CVar = IConsoleManager::Get().FindConsoleVariable(Policy.Key);
				if (!TestNotNull(FString::Printf(TEXT("%s exists"), Policy.Key), CVar)
					|| !TestEqual(FString::Printf(TEXT("%s applied"), Policy.Key), CVar->GetInt(), Policy.Value))
				{
					return;
				}
			}
			TArray<TSharedRef<FActorEntityBridge>> Bridges;
			TSharedPtr<FActorEntityBridge> ActorBridge;
			ON_SCOPE_EXIT
			{
				for (const TSharedRef<FActorEntityBridge>& Bridge : Bridges)
				{
					Bridge->UnBind();
				}
			};
			// Bind every matching transform-component mapping: releasing only the actor transform mapping isolates
			// this lifecycle transition even when another matching mapping remains registered.
			for (const UActorEntitySubsystem::FBridgeMappingInfo& Mapping : UActorEntitySubsystem::Get(ClientCharacter)->GetBridgeMappingInfo())
			{
				if (Mapping.EntityComponentClass.Get() == verse::transform_component::StaticClass() && ClientCharacter->IsA(Mapping.ActorObjectClass.Get()))
				{
					TSharedRef<FActorEntityBridge> Bridge = Mapping.FactoryFunction(ClientCharacter, Target);
					Bridge->ActorEntityComponent = Owner;
					Bridges.Add(Bridge);
					Bridge->Bind();
					if (Mapping.ActorObjectClass.Get() == AActor::StaticClass())
					{
						if (!TestFalse(TEXT("only one actor transform mapping"), ActorBridge.IsValid()))
						{
							return;
						}
						ActorBridge = Bridge;
					}
				}
			}
			if (!TestTrue(TEXT("actor transform mapping exists"), ActorBridge.IsValid()))
			{
				return;
			}
			if (!TestTrue(TEXT("actor transform bridge installed its callback"),
				ClientCharacter->GetRootComponent()->TransformUpdated.IsBoundToObject(ActorBridge.Get())))
			{
				return;
			}
			ActorBridge->UnBind();
			TestFalse(TEXT("released actor transform bridge removed its callback"),
				ClientCharacter->GetRootComponent()->TransformUpdated.IsBoundToObject(ActorBridge.Get()));
			bool bWriteCompleted = false;
			bool bWriteLanded = false;
			RunInClientPredicts([Transform, &bWriteCompleted, &bWriteLanded]()
			{
				const FTransform Before = Transform->GetGlobalFTransformDirect();
				FTransform Requested = Before;
				Requested.AddToTranslation(FVector(75.0, 0.0, 0.0));
				Transform->SetGlobalFTransform(Requested);
				bWriteLanded = Transform->GetGlobalFTransformDirect().Equals(Requested);
				bWriteCompleted = true;
			});
			TestTrue(TEXT("native write completed after actor bridge release"), bWriteCompleted);
			TestTrue(TEXT("native write lands after actor bridge release"), bWriteLanded);
		});

		It("native policy changes after bind and rejects equal writes", [this]()
		{
			if (!SetUpWorlds())
			{
				return;
			}
			IConsoleVariable* ReadPolicy = IConsoleManager::Get().FindConsoleVariable(TEXT("SceneGraph.Predicts.TransformBridgeRead"));
			IConsoleVariable* WritePolicy = IConsoleManager::Get().FindConsoleVariable(TEXT("SceneGraph.Predicts.TransformBridgeWrite"));
			if (!TestTrue(TEXT("bridge policy variables exist"), ReadPolicy && WritePolicy))
			{
				return;
			}
			if (!TestTrue(TEXT("character movement updates the pawn root"), ClientCharacter->GetCharacterMovement() && ClientCharacter->GetRootComponent()
				&& ClientCharacter->GetCharacterMovement()->UpdatedComponent == ClientCharacter->GetRootComponent()))
			{
				return;
			}
			FTransform BeforeGlobal, BeforeLocal;
			Fixture.CVars.SetInt(TEXT("SceneGraph.Predicts.TransformBridgeRead"), 2);
			Fixture.CVars.SetInt(TEXT("SceneGraph.Predicts.TransformBridgeWrite"), 2);
			int32 Runs = 0;
			FTransform GlobalRead, LocalRead, AfterEqualGlobal, AfterEqualLocal, AfterChanged;
			AddExpectedError(TEXT("under its predicts access policy"), EAutomationExpectedErrorFlags::Contains, 5);
			RunInClientPredicts([this, &Runs, &BeforeGlobal, &BeforeLocal, &GlobalRead, &LocalRead, &AfterEqualGlobal, &AfterEqualLocal, &AfterChanged]()
			{
				++Runs;
				BeforeGlobal = ClientTransform->GetGlobalFTransformDirect();
				BeforeLocal = ClientTransform->GetLocalFTransformDirect();
				GlobalRead = ClientTransform->GetGlobalFTransform();
				LocalRead = ClientTransform->GetLocalFTransform();
				ClientTransform->SetGlobalFTransform(BeforeGlobal);
				AfterEqualGlobal = ClientTransform->GetGlobalFTransformDirect();
				ClientTransform->SetLocalFTransform(BeforeLocal);
				AfterEqualLocal = ClientTransform->GetLocalFTransformDirect();
				FTransform Changed = BeforeGlobal;
				Changed.AddToTranslation(FVector(500.0, 0.0, 0.0));
				ClientTransform->SetGlobalFTransform(Changed);
				AfterChanged = ClientTransform->GetGlobalFTransformDirect();
			});
			TestTrue(TEXT("client predicted handler ran"), Runs > 0);
			TestFalse(TEXT("nonidentity global pose distinguishes a refused read"), BeforeGlobal.Equals(FTransform::Identity));
			TestFalse(TEXT("nonidentity local pose distinguishes a refused read"), BeforeLocal.Equals(FTransform::Identity));
			TestTrue(TEXT("global read returns identity"), GlobalRead.Equals(FTransform::Identity));
			TestTrue(TEXT("local read returns identity"), LocalRead.Equals(FTransform::Identity));
			TestTrue(TEXT("equal global write left value unchanged"), AfterEqualGlobal.Equals(BeforeGlobal));
			TestTrue(TEXT("equal local write left value unchanged"), AfterEqualLocal.Equals(BeforeLocal));
			TestTrue(TEXT("different global write was refused"), AfterChanged.Equals(BeforeGlobal));

			Fixture.CVars.SetInt(TEXT("SceneGraph.Predicts.TransformBridgeRead"), 0);
			Fixture.CVars.SetInt(TEXT("SceneGraph.Predicts.TransformBridgeWrite"), 0);
			Runs = 0;
			FTransform AllowedGlobal, AllowedLocal, AllowedWrite, ExpectedGlobal, ExpectedLocal;
			RunInClientPredicts([this, &Runs, &ExpectedGlobal, &ExpectedLocal, &AllowedGlobal, &AllowedLocal, &AllowedWrite]()
			{
				++Runs;
				ExpectedGlobal = ClientTransform->GetGlobalFTransformDirect();
				ExpectedLocal = ClientTransform->GetLocalFTransformDirect();
				AllowedGlobal = ClientTransform->GetGlobalFTransform();
				AllowedLocal = ClientTransform->GetLocalFTransform();
				FTransform Changed = AllowedGlobal;
				Changed.AddToTranslation(FVector(500.0, 0.0, 0.0));
				ClientTransform->SetGlobalFTransform(Changed);
				AllowedWrite = ClientTransform->GetGlobalFTransformDirect();
			});
			TestTrue(TEXT("client handler ran after policy changed"), Runs > 0);
			TestTrue(TEXT("allowed global read sees current cached pose"), AllowedGlobal.Equals(ExpectedGlobal));
			TestTrue(TEXT("allowed local read sees current cached pose"), AllowedLocal.Equals(ExpectedLocal));
			TestTrue(TEXT("allowed global write took effect inside handler"), AllowedWrite.GetLocation().Equals(AllowedGlobal.GetLocation() + FVector(500.0, 0.0, 0.0), 0.01));
			TestTrue(TEXT("movement still updates the pawn root"), ClientCharacter->GetCharacterMovement() && ClientCharacter->GetRootComponent()
				&& ClientCharacter->GetCharacterMovement()->UpdatedComponent == ClientCharacter->GetRootComponent());
		});

		It("actor override wins over fallback cvars", [this]()
		{
			ReadOverride = 0;
			WriteOverride = 0;
			if (!SetUpWorlds())
			{
				return;
			}
			if (!TestTrue(TEXT("bridge policy variables exist"), IConsoleManager::Get().FindConsoleVariable(TEXT("SceneGraph.Predicts.TransformBridgeRead"))
				&& IConsoleManager::Get().FindConsoleVariable(TEXT("SceneGraph.Predicts.TransformBridgeWrite"))))
			{
				return;
			}
			const FActorEntityInteropRules* Rule = UActorEntitySubsystem::Get(Fixture.ClientContext.World)->FindInteropRulesForActor(TNotNull<const AActor*>(ClientCharacter));
			if (!TestTrue(TEXT("client character selected the override rule"), Rule && Rule->ActorClass.Get() == ACharacter::StaticClass()
				&& Rule->PredictsTransformBridgeReadPolicy == 0 && Rule->PredictsTransformBridgeWritePolicy == 0))
			{
				return;
			}
			Fixture.CVars.SetInt(TEXT("SceneGraph.Predicts.TransformBridgeRead"), 2);
			Fixture.CVars.SetInt(TEXT("SceneGraph.Predicts.TransformBridgeWrite"), 2);
			// Access policy must not stand in for the actual movement/root relationship.
			if (!TestTrue(TEXT("override target remains physically driven before prediction"), ClientCharacter->GetCharacterMovement() && ClientCharacter->GetRootComponent()
				&& ClientCharacter->GetCharacterMovement()->UpdatedComponent == ClientCharacter->GetRootComponent()))
			{
				return;
			}
			const TSharedRef<int32> Runs = MakeShared<int32>(0);
			const TSharedRef<FTransform> Expected = MakeShared<FTransform>();
			const TSharedRef<FTransform> Read = MakeShared<FTransform>();
			const TSharedRef<FTransform> Written = MakeShared<FTransform>();
			ON_SCOPE_EXIT
			{
				ClientProbe->OnRunBegin = nullptr;
			};
			ClientProbe->OnRunBegin = [this, Runs, Expected, Read, Written](uint64, bool)
			{
				if ((*Runs)++ != 0)
				{
					return;
				}
				*Expected = ClientTransform->GetGlobalFTransformDirect();
				*Read = ClientTransform->GetGlobalFTransform();
				FTransform Changed = *Read;
				Changed.AddToTranslation(FVector(125.0, 0.0, 0.0));
				ClientTransform->SetGlobalFTransform(Changed);
				*Written = ClientTransform->GetGlobalFTransformDirect();
			};
			for (int32 Tick = 0; Tick < 120 && *Runs == 0; ++Tick)
			{
				Fixture.Tick();
			}
			ClientProbe->OnRunBegin = nullptr;
			TestTrue(TEXT("client predicted handler ran"), *Runs > 0);
			TestFalse(TEXT("nonidentity pose distinguishes a refused read"), Expected->Equals(FTransform::Identity));
			TestTrue(TEXT("override allowed the read"), Read->Equals(*Expected));
			TestTrue(TEXT("override allowed the write"), Written->GetLocation().Equals(Expected->GetLocation() + FVector(125.0, 0.0, 0.0), 0.01));
			TestTrue(TEXT("override preserved root movement ownership"), ClientCharacter->GetCharacterMovement() && ClientCharacter->GetRootComponent()
				&& ClientCharacter->GetCharacterMovement()->UpdatedComponent == ClientCharacter->GetRootComponent());
		});

		It("pawn read policy is snapshotted when the pawn root binds", [this]()
		{
			Fixture.CVars.SetInt(TEXT("SceneGraph.Predicts.PawnTransformRead"), 2);
			Fixture.CVars.SetInt(TEXT("SceneGraph.Predicts.TransformBridgeRead"), 0);
			if (!SetUpWorlds())
			{
				return;
			}
			FTransform Expected, Read;
			auto ReadRoot = [this, &Expected, &Read]()
			{
				return RunInClientPredicts([this, &Expected, &Read]()
				{
					Expected = ClientTransform->GetGlobalFTransformDirect();
					Read = ClientTransform->GetGlobalFTransform();
				});
			};
			AddExpectedError(TEXT("under its predicts access policy"), EAutomationExpectedErrorFlags::Contains, 2);
			if (!ReadRoot())
			{
				return;
			}
			TestFalse(TEXT("nonidentity pose distinguishes a refused read"), Expected.Equals(FTransform::Identity));
			TestTrue(TEXT("pawn policy 2 refuses the read over bridge policy 0"), Read.Equals(FTransform::Identity));

			Fixture.CVars.SetInt(TEXT("SceneGraph.Predicts.PawnTransformRead"), 0);
			if (!ReadRoot())
			{
				return;
			}
			TestTrue(TEXT("a pawn policy change waits for the next bind"), Read.Equals(FTransform::Identity));
		});

		It("actor rule read policy wins over the pawn policy", [this]()
		{
			ReadOverride = 2;
			Fixture.CVars.SetInt(TEXT("SceneGraph.Predicts.PawnTransformRead"), 0);
			if (!SetUpWorlds())
			{
				return;
			}
			AddExpectedError(TEXT("under its predicts access policy"), EAutomationExpectedErrorFlags::Contains, 1);
			FTransform Expected, Read;
			if (!RunInClientPredicts([this, &Expected, &Read]()
			{
				Expected = ClientTransform->GetGlobalFTransformDirect();
				Read = ClientTransform->GetGlobalFTransform();
			}))
			{
				return;
			}
			TestFalse(TEXT("nonidentity pose distinguishes a refused read"), Expected.Equals(FTransform::Identity));
			TestTrue(TEXT("rule policy 2 refuses the read over pawn policy 0"), Read.Equals(FTransform::Identity));
		});

		It("pawn policy leaves an ordinary actor's bridge on the bridge policy", [this]()
		{
			Fixture.CVars.SetInt(TEXT("SceneGraph.Predicts.PawnTransformRead"), 0);
			Fixture.CVars.SetInt(TEXT("SceneGraph.Predicts.TransformBridgeRead"), 2);
			if (!SetUpWorlds())
			{
				return;
			}
			UWorld* World = Fixture.ClientContext.World;
			UE::Cadence::Tests::FScopedGWorld Scope(World);
			TStrongObjectPtr<AActor> Actor(World->SpawnActor<AActor>());
			TStrongObjectPtr<verse::entity> Target(CreateIsolatedClientEntity());
			if (!TestTrue(TEXT("ordinary actor and isolated entity exist"), Actor.IsValid() && Target.IsValid()))
			{
				return;
			}
			ON_SCOPE_EXIT
			{
				Actor->Destroy(true);
				FEntityAutomationAccess::Shutdown(Target.Get(), World);
			};
			Actor->SetRole(ROLE_SimulatedProxy);
			TStrongObjectPtr<USceneComponent> Scene(NewObject<USceneComponent>(Actor.Get()));
			TStrongObjectPtr<UActorEntityComponent> Owner(NewObject<UActorEntityComponent>(Actor.Get()));
			Actor->SetRootComponent(Scene.Get());
			Actor->AddInstanceComponent(Scene.Get());
			Scene->RegisterComponent();
			Scene->SetWorldLocation(FVector(5300.0, 100.0, 1100.0));
			Owner->SetRootEntity(Target.Get());
			Owner->SetRemoveEntityOnDestruction(false);
			verse::transform_component* Transform = Target->CreateComponentNative<verse::transform_component>();
			TSharedPtr<FActorEntityBridge> Bridge = CreateTransformBridge(Actor.Get(), Target.Get(), Owner.Get());
			if (!TestTrue(TEXT("ordinary bridge fixture exists without a pawn"), Transform && Bridge && !Cast<APawn>(Actor.Get())) || !Transform || !Bridge.IsValid())
			{
				return;
			}
			ON_SCOPE_EXIT
			{
				Bridge->UnBind();
			};
			Bridge->Bind();
			if (!TestTrue(TEXT("ordinary transform is physically bridged"), UActorEntitySubsystem::Get(World)->IsTransformBridgedTo(*Transform, *Scene.Get())))
			{
				return;
			}
			AddExpectedError(TEXT("under its predicts access policy"), EAutomationExpectedErrorFlags::Contains, 1);
			FTransform OrdinaryExpected, OrdinaryRead, PawnExpected, PawnRead;
			if (!RunInClientPredicts([this, Transform, &OrdinaryExpected, &OrdinaryRead, &PawnExpected, &PawnRead]()
			{
				OrdinaryExpected = Transform->GetGlobalFTransformDirect();
				OrdinaryRead = Transform->GetGlobalFTransform();
				PawnExpected = ClientTransform->GetGlobalFTransformDirect();
				PawnRead = ClientTransform->GetGlobalFTransform();
			}))
			{
				return;
			}
			TestFalse(TEXT("nonidentity ordinary pose distinguishes a refused read"), OrdinaryExpected.Equals(FTransform::Identity));
			TestTrue(TEXT("ordinary actor root follows bridge policy 2"), OrdinaryRead.Equals(FTransform::Identity));
			TestTrue(TEXT("pawn root in the same handler follows pawn policy 0"), PawnRead.Equals(PawnExpected));
		});

		It("native write policy gates missing-component setters before insertion", [this]()
		{
			if (!SetUpWorlds())
			{
				return;
			}
			UCadenceStateCacheSubsystem* StateCache = UCadenceStateCacheSubsystem::GetActiveFor(Fixture.ClientContext.World);
			if (!TestNotNull(TEXT("client state cache"), StateCache)
				|| !TestNotNull(TEXT("native write policy exists"), IConsoleManager::Get().FindConsoleVariable(TEXT("SceneGraph.Predicts.TransformWrite")))
				|| !TestNotNull(TEXT("transform add policy exists"), IConsoleManager::Get().FindConsoleVariable(TEXT("SceneGraph.Predicts.TransformAdd"))))
			{
				return;
			}
			Fixture.CVars.SetInt(TEXT("SceneGraph.Predicts.TransformAdd"), 0);
			AddExpectedError(TEXT("can't write the native Scene Graph transform"), EAutomationExpectedErrorFlags::Contains, 4);
			auto CountNativeWriteWarnings = [this]() -> int32
			{
				TArray<FAutomationExpectedMessage> Messages;
				GetExpectedMessages(Messages);
				const FAutomationExpectedMessage* Warning = Messages.FindByPredicate([](const FAutomationExpectedMessage& Message)
				{
					return Message.MessagePatternString == TEXT("can't write the native Scene Graph transform");
				});
				return TestNotNull(TEXT("native write warning expectation remains registered"), Warning) ? Warning->ActualNumberOfOccurrences : INDEX_NONE;
			};
			for (const int32 Policy : {2, 0, 1})
			{
				const int32 WarningsBefore = CountNativeWriteWarnings();
				if (WarningsBefore == INDEX_NONE)
				{
					return;
				}
				Fixture.CVars.SetInt(TEXT("SceneGraph.Predicts.TransformWrite"), Policy);
				verse::entity* ServerGlobalTarget = nullptr;
				verse::entity* ServerLocalTarget = nullptr;
				{
					UE::Cadence::Tests::FScopedGWorld Scope(Fixture.ServerContext.World);
					verse::simulation_entity* Sim = ASimulationEntity::GetSimulationEntity(Fixture.ServerContext.World, Fixture.ServerContext.World->PersistentLevel);
					if (!TestNotNull(TEXT("target simulation entity"), Sim))
					{
						return;
					}
					ServerGlobalTarget = FEntityAutomationAccess::CreateEntity(Sim);
					ServerLocalTarget = FEntityAutomationAccess::CreateEntity(Sim);
					if (!TestTrue(TEXT("transform-free server targets exist"), ServerGlobalTarget && ServerLocalTarget))
					{
						return;
					}
					UE::SceneGraphAPI::GetOrCreateTransientComponentByType<verse::replication_component>(ServerGlobalTarget);
					UE::SceneGraphAPI::GetOrCreateTransientComponentByType<verse::replication_component>(ServerLocalTarget);
				}
				verse::entity* GlobalTarget = nullptr;
				verse::entity* LocalTarget = nullptr;
				for (int32 Tick = 0; Tick < 600 && (!GlobalTarget || !LocalTarget); ++Tick)
				{
					Fixture.Tick();
					GlobalTarget = Fixture.TestWorld->FindReplicatedObjectOnClient(ServerGlobalTarget, Fixture.ClientId);
					LocalTarget = Fixture.TestWorld->FindReplicatedObjectOnClient(ServerLocalTarget, Fixture.ClientId);
				}
				if (!TestTrue(TEXT("transform-free targets replicated"), GlobalTarget && LocalTarget)
					|| !TestTrue(TEXT("both client targets start without a transform"), !GlobalTarget->GetComponentByType<verse::transform_component>() && !LocalTarget->GetComponentByType<verse::transform_component>()))
				{
					return;
				}
				const FTransform Requested(FRotator(0.0, 35.0, 0.0), FVector(325.0, 75.0, 40.0));
				bool bHasGlobalTransform = false;
				bool bHasLocalTransform = false;
				verse::transform_component* GlobalTransform = nullptr;
				verse::transform_component* LocalTransform = nullptr;
				struct FWriteNotification
				{
					UObject* Object = nullptr;
					IReplicatedMovementHandler::EPredictedAccess Access = IReplicatedMovementHandler::EPredictedAccess::Write;
					bool bAttached = false;
				};
				TArray<FWriteNotification> WriteNotifications;
				int32 ReadNotifications = 0;
				int32 TrackedDelta = INDEX_NONE;
				FTransform WrittenGlobal, WrittenLocal;
				UWorld* World = Fixture.ClientContext.World;
				IReplicatedMovementHandler* Previous = World->GetReplicatedMovementHandler();
				if (!TestNotNull(TEXT("real client movement handler is installed for component insertion"), Previous))
				{
					return;
				}
				FTrackingMovementHandler Handler(*Previous);
				World->ClearReplicatedMovementHandler(Previous);
				World->SetReplicatedMovementHandler(&Handler);
				ON_SCOPE_EXIT
				{
					World->ClearReplicatedMovementHandler(&Handler);
					World->SetReplicatedMovementHandler(Previous);
				};
				if (!RunInClientPredicts([this, StateCache, GlobalTarget, LocalTarget, Requested, &Handler,
					&WriteNotifications, &ReadNotifications, &TrackedDelta, &GlobalTransform, &LocalTransform,
					&bHasGlobalTransform, &bHasLocalTransform, &WrittenGlobal, &WrittenLocal]()
				{
					TArray<UObject*> TrackedBefore, TrackedAfter;
					StateCache->GetTrackedObjects(TrackedBefore);
					Handler.OnAccess = [&WriteNotifications, &ReadNotifications](UObject* Object, IReplicatedMovementHandler::EPredictedAccess Access)
					{
						if (Access == IReplicatedMovementHandler::EPredictedAccess::Write || Access == IReplicatedMovementHandler::EPredictedAccess::Add)
						{
							const verse::transform_component* Transform = Cast<verse::transform_component>(Object);
							const verse::entity* Entity = Transform ? Transform->GetEntity() : nullptr;
							WriteNotifications.Add({Object, Access, Entity && Entity->GetComponentByType<verse::transform_component>() == Transform});
						}
						else if (Access == IReplicatedMovementHandler::EPredictedAccess::Read)
						{
							++ReadNotifications;
						}
					};
					{
						// Observe only the synchronous native setters; all four hooks still forward to real Cadence.
						ON_SCOPE_EXIT
						{
							Handler.OnAccess = nullptr;
						};
						UE::SceneGraphAPI::SetGlobalFTransform(GlobalTarget, Requested);
						UE::SceneGraphAPI::SetLocalFTransform(LocalTarget, Requested);
					}
					StateCache->GetTrackedObjects(TrackedAfter);
					TrackedDelta = TrackedAfter.Num() - TrackedBefore.Num();
					GlobalTransform = GlobalTarget->GetComponentByType<verse::transform_component>();
					LocalTransform = LocalTarget->GetComponentByType<verse::transform_component>();
					if (GlobalTransform)
					{
						bHasGlobalTransform = true;
						WrittenGlobal = GlobalTransform->GetGlobalFTransformDirect();
					}
					if (LocalTransform)
					{
						bHasLocalTransform = true;
						WrittenLocal = LocalTransform->GetLocalFTransformDirect();
					}
				}))
				{
					return;
				}
				TestEqual(TEXT("missing-component setters issued no predicted reads"), ReadNotifications, 0);
				if (Policy == 2)
				{
					TestFalse(TEXT("refused global setter added no component"), bHasGlobalTransform);
					TestFalse(TEXT("refused local setter added no component"), bHasLocalTransform);
					TestEqual(TEXT("refused setters registered no tracked objects"), TrackedDelta, 0);
					TestEqual(TEXT("refused setters issued no predicted writes"), WriteNotifications.Num(), 0);
				}
				else
				{
					// AddTransformComponent installs the pose through the checked setter before AddComponent, so the write lands detached.
					auto IsNotification = [&WriteNotifications](int32 Index, const UObject* Object, IReplicatedMovementHandler::EPredictedAccess Access, bool bAttached)
					{
						return WriteNotifications.IsValidIndex(Index) && WriteNotifications[Index].Object == Object
							&& WriteNotifications[Index].Access == Access && WriteNotifications[Index].bAttached == bAttached;
					};
					using EPredictedAccess = IReplicatedMovementHandler::EPredictedAccess;
					if (TestEqual(TEXT("allowed setters each issued one write and one add"), WriteNotifications.Num(), 4))
					{
						TestTrue(TEXT("allowed global setter wrote its component before insertion"), bHasGlobalTransform && IsNotification(0, GlobalTransform, EPredictedAccess::Write, false));
						TestTrue(TEXT("allowed global setter added its component once attached"), bHasGlobalTransform && IsNotification(1, GlobalTransform, EPredictedAccess::Add, true));
						TestTrue(TEXT("allowed local setter wrote its component before insertion"), bHasLocalTransform && IsNotification(2, LocalTransform, EPredictedAccess::Write, false));
						TestTrue(TEXT("allowed local setter added its component once attached"), bHasLocalTransform && IsNotification(3, LocalTransform, EPredictedAccess::Add, true));
					}
					TestTrue(TEXT("allowed global setter wrote the requested pose"), WrittenGlobal.Equals(Requested));
					TestTrue(TEXT("allowed local setter wrote the requested pose"), WrittenLocal.Equals(Requested));
					// A write records provider access immediately; the next normal gather admits its source, not the setter itself.
					const bool bTracked = Fixture.TickUntil([StateCache, GlobalTransform, LocalTransform]()
					{
						TArray<UObject*> Tracked;
						StateCache->GetTrackedObjects(Tracked);
						return StateCache->IsTracked(GlobalTransform) && StateCache->IsTracked(LocalTransform)
							&& Tracked.Contains(GlobalTransform) && Tracked.Contains(LocalTransform);
					}, 120);
					TestTrue(TEXT("normal provider gather admitted both written components to the state cache"), bTracked);
				}
				const int32 WarningsAfter = CountNativeWriteWarnings();
				TestEqual(FString::Printf(TEXT("native write policy %d emits its own warning count"), Policy),
					WarningsAfter - WarningsBefore, Policy == 0 ? 0 : 2);
			}

			UE::Cadence::Tests::FScopedGWorld Scope(Fixture.ClientContext.World);
			TStrongObjectPtr<verse::entity> ExistingTarget(CreateIsolatedClientEntity());
			if (!TestNotNull(TEXT("client target for duplicate transform addition"), ExistingTarget.Get()))
			{
				return;
			}
			verse::transform_component* ExistingTransform = ExistingTarget->CreateComponentNative<verse::transform_component>();
			if (!TestNotNull(TEXT("existing transform for duplicate addition"), ExistingTransform))
			{
				return;
			}
			ExistingTransform->SetLocalFTransform(FTransform(FRotator(0.0, 20.0, 0.0), FVector(170.0, 80.0, 25.0)));
			const FTransform BeforeLocal = ExistingTransform->GetLocalFTransformUntracked();
			const FTransform BeforeGlobal = ExistingTransform->GetGlobalFTransformUntracked();
			FTransform DuplicatePose = BeforeLocal;
			DuplicatePose.AddToTranslation(FVector(250.0, 0.0, 0.0));
			verse::transform_component* DuplicateResult = ExistingTransform;
			bool bDuplicateCallCompleted = false;
			Fixture.CVars.SetInt(TEXT("SceneGraph.Predicts.TransformWrite"), 0);
			ON_SCOPE_EXIT
			{
				Fixture.CVars.SetInt(TEXT("SceneGraph.Predicts.TransformWrite"), 0);
			};
			RunInClientPredicts([&, this]()
			{
				Fixture.CVars.SetInt(TEXT("SceneGraph.Predicts.TransformWrite"), 4);
				// Restore before the probe continues; the outer restore also covers a runtime-error unwind.
				ON_SCOPE_EXIT
				{
					Fixture.CVars.SetInt(TEXT("SceneGraph.Predicts.TransformWrite"), 0);
				};
				IConsoleVariable* WritePolicy = IConsoleManager::Get().FindConsoleVariable(TEXT("SceneGraph.Predicts.TransformWrite"));
				if (!TestTrue(TEXT("duplicate addition is tested under native write policy 4"), WritePolicy && WritePolicy->GetInt() == 4))
				{
					return;
				}
				DuplicateResult = UE::SceneGraphAPI::AddTransformComponent(ExistingTarget.Get(), &DuplicatePose);
				bDuplicateCallCompleted = true;
			});
			Fixture.CVars.SetInt(TEXT("SceneGraph.Predicts.TransformWrite"), 0);
			TestTrue(TEXT("duplicate addition completed without aborting the predicted callback"), bDuplicateCallCompleted);
			TestNull(TEXT("duplicate addition returned no component"), DuplicateResult);
			TestTrue(TEXT("duplicate addition retained the original component"), ExistingTarget->GetComponentByType<verse::transform_component>() == ExistingTransform);
			TestTrue(TEXT("duplicate addition left the original local pose unchanged"), ExistingTransform->GetLocalFTransformDirect().Equals(BeforeLocal));
			TestTrue(TEXT("duplicate addition left the original global pose unchanged"), ExistingTransform->GetGlobalFTransformDirect().Equals(BeforeGlobal));
		});

		It("bridge bindings preserve individual policy snapshots through repeated unbind", [this]()
		{
			if (!SetUpWorlds())
			{
				return;
			}
			UE::Cadence::Tests::FScopedGWorld Scope(Fixture.ClientContext.World);
			UActorEntityComponent* Owner = ClientCharacter->FindComponentByClass<UActorEntityComponent>();
			if (!TestNotNull(TEXT("actual owner for same-owner bindings"), Owner))
			{
				return;
			}
			Fixture.CVars.SetInt(TEXT("SceneGraph.Predicts.TransformRead"), 2);
			Fixture.CVars.SetInt(TEXT("SceneGraph.Predicts.TransformWrite"), 2);
			Fixture.CVars.SetInt(TEXT("SceneGraph.Predicts.TransformBridgeRead"), 0);
			Fixture.CVars.SetInt(TEXT("SceneGraph.Predicts.TransformBridgeWrite"), 0);
			AddExpectedError(TEXT("can't read the transform of"), EAutomationExpectedErrorFlags::Contains, 11);
			AddExpectedError(TEXT("can't write the transform of"), EAutomationExpectedErrorFlags::Contains, 13);
			for (const bool bRemoveFirst : {true, false})
			{
				verse::entity* Target = CreateIsolatedClientEntity();
				if (!Target)
				{
					return;
				}
				verse::transform_component* Transform = Target->CreateComponentNative<verse::transform_component>();
				Transform->SetPredictsTransformAccessPolicies(
					bRemoveFirst ? UE::EPredictsTransformAccessPolicy::Skip : UE::EPredictsTransformAccessPolicy::Proceed,
					bRemoveFirst ? UE::EPredictsTransformAccessPolicy::Proceed : UE::EPredictsTransformAccessPolicy::Skip);
				TSharedPtr<FActorEntityBridge> First = CreateTransformBridge(ClientCharacter, Target, Owner);
				TSharedPtr<FActorEntityBridge> Second = CreateTransformBridge(ClientCharacter, Target, Owner);
				if (!First || !Second)
				{
					return;
				}
				ON_SCOPE_EXIT
				{
					First->UnBind();
					Second->UnBind();
				};
				ReadOverride = 0;
				WriteOverride = 2;
				if (!SetRule(Fixture.ClientContext.World))
				{
					return;
				}
				First->Bind();
				ReadOverride = 2;
				WriteOverride = 0;
				if (!SetRule(Fixture.ClientContext.World))
				{
					return;
				}
				First->Bind();
				if (!CheckTransformAccess(Transform, 0, 2))
				{
					return;
				}
				Second->Bind();
				Second->Bind();
				if (!CheckTransformAccess(Transform, 2, 2))
				{
					return;
				}
				TSharedPtr<FActorEntityBridge> Removed = bRemoveFirst ? First : Second;
				TSharedPtr<FActorEntityBridge> Survivor = bRemoveFirst ? Second : First;
				Removed->UnBind();
				Removed->UnBind();
				const int32 SurvivorRead = bRemoveFirst ? 2 : 0;
				const int32 SurvivorWrite = bRemoveFirst ? 0 : 2;
				if (!CheckTransformAccess(Transform, SurvivorRead, SurvivorWrite))
				{
					return;
				}
				ReadOverride = 1;
				WriteOverride = 1;
				if (!SetRule(Fixture.ClientContext.World))
				{
					return;
				}
				Survivor->Bind();
				if (!CheckTransformAccess(Transform, SurvivorRead, SurvivorWrite))
				{
					return;
				}
				Removed->Bind();
				Removed->Bind();
				if (!CheckTransformAccess(Transform, FMath::Max(SurvivorRead, 1), FMath::Max(SurvivorWrite, 1)))
				{
					return;
				}
				Survivor->UnBind();
				Survivor->UnBind();
				if (!CheckTransformAccess(Transform, 1, 1))
				{
					return;
				}
				Survivor->UnBind();
				if (!CheckTransformAccess(Transform, 1, 1))
				{
					return;
				}
				Removed->UnBind();
				Removed->UnBind();
				if (!CheckTransformAccess(Transform, bRemoveFirst ? 2 : 0, bRemoveFirst ? 0 : 2))
				{
					return;
				}
			}
		});

		It("shared transform combines live fallback with explicit policies", [this]()
		{
			if (!SetUpWorlds())
			{
				return;
			}
			UE::Cadence::Tests::FScopedGWorld Scope(Fixture.ClientContext.World);
			Fixture.CVars.SetInt(TEXT("ActorEntity.Enabled"), 0);
			Fixture.CVars.SetInt(TEXT("SceneGraph.Predicts.TransformRead"), 0);
			Fixture.CVars.SetInt(TEXT("SceneGraph.Predicts.TransformWrite"), 0);
			ACharacter* OtherActor = Fixture.ClientContext.World->SpawnActor<ACharacter>(ACharacter::StaticClass(), FVector(4000.0, 0.0, 1000.0), FRotator::ZeroRotator);
			if (!TestNotNull(TEXT("second local actor"), OtherActor))
			{
				return;
			}
			ON_SCOPE_EXIT
			{
				OtherActor->Destroy();
			};
			TStrongObjectPtr<UActorEntityComponent> OtherOwner(NewObject<UActorEntityComponent>(OtherActor));
			UActorEntityComponent* FirstOwner = ClientCharacter->FindComponentByClass<UActorEntityComponent>();
			if (!TestTrue(TEXT("different actual owners exist"), OtherOwner.Get() && FirstOwner && OtherOwner.Get() != FirstOwner))
			{
				return;
			}
			// Five mixed checks per floor/order contribute 24 read + 24 write warnings.
			// Removing fallback adds 4+4, removing explicit adds 6+3; mixed-axis bindings add 10+10.
			AddExpectedError(TEXT("can't read the transform of"), EAutomationExpectedErrorFlags::Contains, 44);
			AddExpectedError(TEXT("can't write the transform of"), EAutomationExpectedErrorFlags::Contains, 41);
			for (const bool bRemoveFallbackFirst : {true, false})
			{
				for (int32 ReadFloor = 0; ReadFloor <= 2; ++ReadFloor)
				{
					const int32 WriteFloor = 2 - ReadFloor;
					verse::entity* Target = CreateIsolatedClientEntity();
					if (!Target)
					{
						return;
					}
					verse::transform_component* Transform = Target->CreateComponentNative<verse::transform_component>();
					TSharedPtr<FActorEntityBridge> Fallback = CreateTransformBridge(ClientCharacter, Target, FirstOwner);
					TSharedPtr<FActorEntityBridge> Explicit = CreateTransformBridge(OtherActor, Target, OtherOwner.Get());
					if (!Fallback || !Explicit)
					{
						return;
					}
					ON_SCOPE_EXIT
					{
						if (Fallback)
						{
							Fallback->UnBind();
						}
						if (Explicit)
						{
							Explicit->UnBind();
						}
					};
					ReadOverride = -1;
					WriteOverride = -1;
					if (!SetRule(Fixture.ClientContext.World))
					{
						return;
					}
					Fallback->Bind();
					ReadOverride = ReadFloor;
					WriteOverride = WriteFloor;
					if (!SetRule(Fixture.ClientContext.World))
					{
						return;
					}
					Explicit->Bind();
					TestTrue(TEXT("both actual owners installed actor callbacks"), ClientCharacter->GetRootComponent()->TransformUpdated.IsBoundToObject(Fallback.Get())
						&& OtherActor->GetRootComponent()->TransformUpdated.IsBoundToObject(Explicit.Get()));
					for (const FIntPoint Globals : {FIntPoint(0, 2), FIntPoint(2, 0), FIntPoint(1, 1), FIntPoint(0, 0)})
					{
						Fixture.CVars.SetInt(TEXT("SceneGraph.Predicts.TransformBridgeRead"), Globals.X);
						Fixture.CVars.SetInt(TEXT("SceneGraph.Predicts.TransformBridgeWrite"), Globals.Y);
						if (!CheckTransformAccess(Transform, FMath::Max(ReadFloor, Globals.X), FMath::Max(WriteFloor, Globals.Y)))
						{
							return;
						}
					}
					ReadOverride = WriteFloor;
					WriteOverride = ReadFloor;
					if (!SetRule(Fixture.ClientContext.World))
					{
						return;
					}
					Fallback->Bind();
					Explicit->Bind();
					if (!CheckTransformAccess(Transform, ReadFloor, WriteFloor))
					{
						return;
					}
					TSharedPtr<FActorEntityBridge>& Removed = bRemoveFallbackFirst ? Fallback : Explicit;
					TSharedPtr<FActorEntityBridge>& Survivor = bRemoveFallbackFirst ? Explicit : Fallback;
					// A mutable public owner pointer cannot change the identity captured by a successful bind.
					Removed->ActorEntityComponent = bRemoveFallbackFirst ? OtherOwner.Get() : FirstOwner;
					Removed->UnBind();
					Removed->UnBind();
					if (bRemoveFallbackFirst)
					{
						Fixture.CVars.SetInt(TEXT("SceneGraph.Predicts.TransformBridgeRead"), 2);
						Fixture.CVars.SetInt(TEXT("SceneGraph.Predicts.TransformBridgeWrite"), 2);
						if (!CheckTransformAccess(Transform, ReadFloor, WriteFloor))
						{
							return;
						}
					}
					else
					{
						Fixture.CVars.SetInt(TEXT("SceneGraph.Predicts.TransformBridgeRead"), 0);
						Fixture.CVars.SetInt(TEXT("SceneGraph.Predicts.TransformBridgeWrite"), 2);
						if (!CheckTransformAccess(Transform, 0, 2))
						{
							return;
						}
						Fixture.CVars.SetInt(TEXT("SceneGraph.Predicts.TransformBridgeRead"), 2);
						Fixture.CVars.SetInt(TEXT("SceneGraph.Predicts.TransformBridgeWrite"), 0);
						if (!CheckTransformAccess(Transform, 2, 0))
						{
							return;
						}
					}
					Removed->UnBind();
					Removed.Reset();
					if (!CheckTransformAccess(Transform, bRemoveFallbackFirst ? ReadFloor : 2, bRemoveFallbackFirst ? WriteFloor : 0))
					{
						return;
					}
					Survivor->UnBind();
					Survivor->UnBind();
					if (!CheckTransformAccess(Transform, 0, 0))
					{
						return;
					}
				}
			}
			for (const bool bRemoveFirst : {true, false})
			{
				verse::entity* Target = CreateIsolatedClientEntity();
				if (!Target)
				{
					return;
				}
				verse::transform_component* Transform = Target->CreateComponentNative<verse::transform_component>();
				TSharedPtr<FActorEntityBridge> First = CreateTransformBridge(ClientCharacter, Target, FirstOwner);
				TSharedPtr<FActorEntityBridge> Second = CreateTransformBridge(OtherActor, Target, OtherOwner.Get());
				if (!First || !Second)
				{
					return;
				}
				ON_SCOPE_EXIT
				{
					First->UnBind();
					Second->UnBind();
				};
				ReadOverride = -1;
				WriteOverride = 1;
				if (!SetRule(Fixture.ClientContext.World))
				{
					return;
				}
				First->Bind();
				ReadOverride = 2;
				WriteOverride = -1;
				if (!SetRule(Fixture.ClientContext.World))
				{
					return;
				}
				Second->Bind();
				for (const int32 Global : {0, 2, 0})
				{
					Fixture.CVars.SetInt(TEXT("SceneGraph.Predicts.TransformBridgeRead"), Global);
					Fixture.CVars.SetInt(TEXT("SceneGraph.Predicts.TransformBridgeWrite"), Global);
					if (!CheckTransformAccess(Transform, 2, FMath::Max(1, Global)))
					{
						return;
					}
				}
				TSharedPtr<FActorEntityBridge> Removed = bRemoveFirst ? First : Second;
				TSharedPtr<FActorEntityBridge> Survivor = bRemoveFirst ? Second : First;
				Removed->UnBind();
				Removed->UnBind();
				for (const int32 Global : {0, 2, 0})
				{
					Fixture.CVars.SetInt(TEXT("SceneGraph.Predicts.TransformBridgeRead"), Global);
					Fixture.CVars.SetInt(TEXT("SceneGraph.Predicts.TransformBridgeWrite"), Global);
					if (!CheckTransformAccess(Transform, bRemoveFirst ? 2 : Global, bRemoveFirst ? Global : 1))
					{
						return;
					}
				}
				Survivor->UnBind();
				Survivor->UnBind();
				if (!CheckTransformAccess(Transform, 0, 0))
				{
					return;
				}
			}
		});

		It("never-created interop owner cleanup releases retained factory bindings", [this]()
		{
			if (!SetUpWorlds())
			{
				return;
			}
			UE::Cadence::Tests::FScopedGWorld Scope(Fixture.ClientContext.World);
			if (!TestTrue(TEXT("owner collection runs on the game thread"), IsInGameThread()))
			{
				return;
			}
			Fixture.CVars.SetInt(TEXT("ActorEntity.Enabled"), 0);
			for (const TCHAR* Name : {TEXT("SceneGraph.Predicts.TransformRead"), TEXT("SceneGraph.Predicts.TransformWrite"),
				TEXT("SceneGraph.Predicts.TransformBridgeRead"), TEXT("SceneGraph.Predicts.TransformBridgeWrite")})
			{
				Fixture.CVars.SetInt(Name, 0);
				const IConsoleVariable* Policy = IConsoleManager::Get().FindConsoleVariable(Name);
				if (!TestTrue(FString::Printf(TEXT("owner-collection policy %s applied"), Name), Policy && Policy->GetInt() == 0))
				{
					return;
				}
			}
			TStrongObjectPtr<ACharacter> Actor(Fixture.ClientContext.World->SpawnActor<ACharacter>(ACharacter::StaticClass(), FVector(4800.0, 0.0, 1000.0), FRotator::ZeroRotator));
			if (!TestNotNull(TEXT("live local actor for never-created owner collection"), Actor.Get()))
			{
				return;
			}
			ON_SCOPE_EXIT
			{
				Actor->Destroy();
			};
			Actor->GetCharacterMovement()->SetComponentTickEnabled(false);
			TStrongObjectPtr<verse::entity> Retained(CreateIsolatedClientEntity());
			UActorEntityComponent* Owner = NewObject<UActorEntityComponent>(Actor.Get());
			UActorEntityComponent* SurvivorOwner = ClientCharacter->FindComponentByClass<UActorEntityComponent>();
			UActorEntitySubsystem* Subsystem = UActorEntitySubsystem::Get(Actor.Get());
			USceneComponent* Scene = Actor->GetRootComponent();
			USceneComponent* SurvivorScene = ClientCharacter->GetRootComponent();
			if (!TestTrue(TEXT("collection fixture retains entity, scenes and distinct owners"), Retained.IsValid() && Owner && SurvivorOwner
				&& Owner != SurvivorOwner && Subsystem && Scene && SurvivorScene && Scene != SurvivorScene))
			{
				return;
			}
			Owner->SetRootEntity(Retained.Get());
			Owner->SetRemoveEntityOnDestruction(false);
			verse::transform_component* Transform = Retained->CreateComponentNative<verse::transform_component>();
			if (!TestNotNull(TEXT("same retained transform for collected and surviving owners"), Transform))
			{
				return;
			}
			Transform->SetPredictsTransformAccessPolicies(UE::EPredictsTransformAccessPolicy::Skip, UE::EPredictsTransformAccessPolicy::Proceed);
			TSharedPtr<FActorEntityBridge> Collected = CreateTransformBridge(Actor.Get(), Retained.Get(), Owner);
			TSharedPtr<FActorEntityBridge> Survivor = CreateTransformBridge(ClientCharacter, Retained.Get(), SurvivorOwner);
			if (!Collected || !Survivor)
			{
				return;
			}
			ON_SCOPE_EXIT
			{
				Collected->UnBind();
				Survivor->UnBind();
			};
			ReadOverride = 2;
			WriteOverride = 0;
			if (!SetRule(Fixture.ClientContext.World))
			{
				return;
			}
			Collected->Bind();
			ReadOverride = 0;
			WriteOverride = 2;
			if (!SetRule(Fixture.ClientContext.World))
			{
				return;
			}
			Survivor->Bind();
			if (!TestTrue(TEXT("never-created unregistered owner has a retained physical factory binding"), !Owner->HasBeenCreated() && !Owner->IsRegistered()
				&& !Owner->IsBeingDestroyed() && Owner->GetRootEntity() == Retained.Get() && Subsystem->IsTransformBridgedTo(*Transform, *Scene)
				&& Scene->TransformUpdated.IsBoundToObject(Collected.Get()) && SurvivorScene->TransformUpdated.IsBoundToObject(Survivor.Get())
				&& Subsystem->IsTransformBridgedTo(*Transform, *SurvivorScene)))
			{
				return;
			}
			// Collected (2,0) and survivor (0,2) have distinct floors; a weak owner guard alone cannot satisfy physical unbinding.
			AddExpectedError(TEXT("can't read the transform of"), EAutomationExpectedErrorFlags::Contains, 3);
			AddExpectedError(TEXT("can't write the transform of"), EAutomationExpectedErrorFlags::Contains, 5);
			if (!CheckTransformAccess(Transform, 2, 2))
			{
				return;
			}
			TStrongObjectPtr<verse::entity> MappedEntity(SurvivorOwner->GetRootEntity());
			verse::transform_component* MappedTransform = MappedEntity.IsValid() ? MappedEntity->GetComponentByType<verse::transform_component>() : nullptr;
			if (!TestTrue(TEXT("registered owner retains its separate mapped entity and physical bridge"), SurvivorOwner->HasBeenCreated() && SurvivorOwner->IsRegistered()
				&& MappedEntity.IsValid() && MappedEntity.Get() != Retained.Get() && MappedTransform
				&& Subsystem->FindActorForEntity(MappedEntity.Get()) == ClientCharacter
				&& Subsystem->FindEntityForActor(ClientCharacter, false) == MappedEntity.Get()
				&& Subsystem->IsTransformBridgedTo(*MappedTransform, *SurvivorScene)) || !MappedTransform || !CheckTransformAccess(MappedTransform, 0, 0))
			{
				return;
			}
			UActorEntityComponent* Borrower = NewObject<UActorEntityComponent>(Fixture.ClientContext.World);
			Borrower->SetIsReplicated(false);
			Borrower->SetRootEntity(MappedEntity.Get());
			Borrower->SetRemoveEntityOnDestruction(false);
			if (!TestTrue(TEXT("world-outer borrower references the registered owner's entity without creation or registration"), !Borrower->GetOwner()
				&& Borrower->GetOuter() == Fixture.ClientContext.World && Borrower->GetWorld() == Fixture.ClientContext.World
				&& !Borrower->HasBeenCreated() && !Borrower->IsRegistered() && !Borrower->IsBeingDestroyed()
				&& !Borrower->HasAnyFlags(GARBAGE_COLLECTION_KEEPFLAGS) && Borrower->GetRootEntity() == MappedEntity.Get()))
			{
				return;
			}
			TWeakObjectPtr<UActorEntityComponent> CollectedBorrower(Borrower);
			Borrower = nullptr;
			TWeakObjectPtr<UActorEntityComponent> CollectedOwner(Owner);
			Owner->SetIsReplicated(false);
			Actor->RemoveOwnedComponent(Owner);
			if (!TestTrue(TEXT("detached owner is still never-created and collectable before real GC"), !Owner->HasBeenCreated() && !Owner->IsRegistered()
				&& !Owner->IsBeingDestroyed() && !Owner->HasAnyFlags(GARBAGE_COLLECTION_KEEPFLAGS)
				&& Scene->TransformUpdated.IsBoundToObject(Collected.Get())))
			{
				return;
			}
			Owner = nullptr;
			TArray<TStrongObjectPtr<UWorld>> ActiveWorlds;
			for (const FWorldContext& Context : GEngine->GetWorldContexts())
			{
				if (UWorld* World = Context.World())
				{
					ActiveWorlds.Emplace(World);
				}
			}
			CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS, true);
			if (!TestTrue(TEXT("real GC collected the detached owner and world-outer borrower while registered owner and entities survived"), !CollectedOwner.IsValid()
				&& !CollectedBorrower.IsValid() && Actor.IsValid() && !Actor->IsActorBeingDestroyed() && IsValid(Scene) && Actor->GetRootComponent() == Scene
				&& IsValid(SurvivorOwner) && SurvivorOwner->HasBeenCreated() && SurvivorOwner->IsRegistered() && IsValid(ClientCharacter)
				&& MappedEntity.IsValid() && SurvivorOwner->GetRootEntity() == MappedEntity.Get()
				&& MappedEntity->GetComponentByType<verse::transform_component>() == MappedTransform
				&& Retained.IsValid() && Retained->GetComponentByType<verse::transform_component>() == Transform))
			{
				return;
			}
			bool bReleased = TestFalse(TEXT("collected never-created owner removed its retained factory callback"), Scene->TransformUpdated.IsBoundToObject(Collected.Get()));
			bReleased &= TestFalse(TEXT("collected owner has no physical transform binding"), Subsystem->IsTransformBridgedTo(*Transform, *Scene));
			bReleased &= TestTrue(TEXT("GC preserves the other owner's physical factory binding"), SurvivorScene->TransformUpdated.IsBoundToObject(Survivor.Get())
				&& Subsystem->IsTransformBridgedTo(*Transform, *SurvivorScene));
			bReleased &= TestTrue(TEXT("world-outer never-created borrower preserves the registered owner's entity lookup"),
				Subsystem->FindActorForEntity(MappedEntity.Get()) == ClientCharacter
				&& Subsystem->FindEntityForActor(ClientCharacter, false) == MappedEntity.Get());
			bReleased &= TestTrue(TEXT("world-outer never-created borrower preserves the registered owner's physical transform binding"),
				Subsystem->IsTransformBridgedTo(*MappedTransform, *SurvivorScene));
			const bool bMappedPolicy = CheckTransformAccess(MappedTransform, 0, 0);
			const bool bSurvivorPolicy = CheckTransformAccess(Transform, 0, 2);
			if (!bReleased || !bMappedPolicy || !bSurvivorPolicy)
			{
				return;
			}
			Collected->UnBind();
			Collected->UnBind();
			if (!TestTrue(TEXT("late collected-owner unbind preserves the exact survivor callback"), SurvivorScene->TransformUpdated.IsBoundToObject(Survivor.Get())
				&& Subsystem->IsTransformBridgedTo(*Transform, *SurvivorScene)) || !CheckTransformAccess(Transform, 0, 2))
			{
				return;
			}

			// A registered owner's ordinary teardown must still reach base cleanup and physically unbind an externally retained factory.
			ReadOverride = 2;
			WriteOverride = 0;
			if (!SetRule(Fixture.ClientContext.World, true))
			{
				return;
			}
			TStrongObjectPtr<UActorEntityComponent> CreatedOwner(NewObject<UActorEntityComponent>(Actor.Get()));
			CreatedOwner->SetRootEntity(Retained.Get());
			CreatedOwner->SetRemoveEntityOnDestruction(false);
			CreatedOwner->RegisterComponent();
			if (!TestTrue(TEXT("ordinary owner positive control was created and registered"), CreatedOwner->HasBeenCreated() && CreatedOwner->IsRegistered()))
			{
				return;
			}
			TSharedPtr<FActorEntityBridge> Created = CreateTransformBridge(Actor.Get(), Retained.Get(), CreatedOwner.Get());
			if (!Created)
			{
				return;
			}
			ON_SCOPE_EXIT
			{
				Created->UnBind();
				if (IsValid(CreatedOwner.Get()))
				{
					CreatedOwner->DestroyComponent();
				}
			};
			Created->Bind();
			if (!TestTrue(TEXT("created owner positive control attached the retained callback"), Scene->TransformUpdated.IsBoundToObject(Created.Get())
				&& Subsystem->IsTransformBridgedTo(*Transform, *Scene)) || !CheckTransformAccess(Transform, 2, 2))
			{
				return;
			}
			int32 BaseDestructions = 0;
			const FDelegateHandle DestructionHandle = UE::Engine::OnGameThreadComponentDestructionStarted().AddLambda(
				[&CreatedOwner, &BaseDestructions](UActorComponent& Component)
				{
					if (&Component == CreatedOwner.Get())
					{
						++BaseDestructions;
					}
				});
			ON_SCOPE_EXIT
			{
				UE::Engine::OnGameThreadComponentDestructionStarted().Remove(DestructionHandle);
			};
			CreatedOwner->DestroyComponent();
			bool bCreatedReleased = TestTrue(TEXT("ordinary created-owner teardown reached base exactly once"), !IsValid(CreatedOwner.Get())
				&& CreatedOwner->IsBeingDestroyed() && !CreatedOwner->HasBeenCreated() && !CreatedOwner->IsRegistered() && BaseDestructions == 1);
			bCreatedReleased &= TestFalse(TEXT("ordinary created-owner teardown removed its retained factory callback"), Scene->TransformUpdated.IsBoundToObject(Created.Get()));
			bCreatedReleased &= TestTrue(TEXT("ordinary owner teardown preserved the survivor callback"), SurvivorScene->TransformUpdated.IsBoundToObject(Survivor.Get())
				&& Subsystem->IsTransformBridgedTo(*Transform, *SurvivorScene));
			const bool bCreatedPolicy = CheckTransformAccess(Transform, 0, 2);
			if (!bCreatedReleased || !bCreatedPolicy)
			{
				return;
			}
			Created->UnBind();
			Created->UnBind();
			Collected->UnBind();
			Survivor->UnBind();
			Survivor->UnBind();
			CheckTransformAccess(Transform, 2, 0);
		});

		It("scene-only transaction undo restores the same transform bridge", [this]()
		{
			if (!SetUpWorlds())
			{
				return;
			}
			UE::Cadence::Tests::FScopedGWorld Scope(Fixture.ClientContext.World);
			if (!TestTrue(TEXT("scene transaction starts on the game thread without foreign transaction state"), IsInGameThread() && !GUndo && !GIsTransacting))
			{
				return;
			}
			Fixture.CVars.SetInt(TEXT("ActorEntity.Enabled"), 1);
			const IConsoleVariable* InteropEnabled = IConsoleManager::Get().FindConsoleVariable(TEXT("ActorEntity.Enabled"));
			if (!TestTrue(TEXT("actor entity subsystem creation is enabled for the isolated Game world"), InteropEnabled && InteropEnabled->GetInt() == 1) || !InteropEnabled)
			{
				return;
			}
			for (const TCHAR* Name : {TEXT("SceneGraph.Predicts.TransformRead"), TEXT("SceneGraph.Predicts.TransformWrite"),
				TEXT("SceneGraph.Predicts.TransformBridgeRead"), TEXT("SceneGraph.Predicts.TransformBridgeWrite")})
			{
				Fixture.CVars.SetInt(Name, 0);
				const IConsoleVariable* Policy = IConsoleManager::Get().FindConsoleVariable(Name);
				if (!TestTrue(FString::Printf(TEXT("scene-undo policy %s applied"), Name), Policy && Policy->GetInt() == 0))
				{
					return;
				}
			}
			// FTestWorlds uses PIE packages; isolate all transaction targets and their simulation in a fresh non-PIE Game world.
			const UWorld::InitializationValues Initialization = UWorld::InitializationValues().AllowAudioPlayback(false).RequiresHitProxies(false)
				.CreatePhysicsScene(true).CreateNavigation(false).CreateAISystem(false).ShouldSimulatePhysics(false).CreateFXSystem(false);
			TStrongObjectPtr<UWorld> UndoWorld(UWorld::CreateWorld(EWorldType::Game, false, NAME_None, nullptr, false, SP_NumPlatforms, &Initialization));
			if (!TestNotNull(TEXT("isolated non-PIE Game world for scene transaction"), UndoWorld.Get()))
			{
				return;
			}
			GEngine->CreateNewWorldContext(EWorldType::Game).SetCurrentWorld(UndoWorld.Get());
			UE::Cadence::Tests::FScopedGWorld UndoWorldScope(UndoWorld.Get());
			ON_SCOPE_EXIT
			{
				UndoWorld->DestroyWorld(false);
				GEngine->DestroyWorldContext(UndoWorld.Get());
			};
			Fixture.CVars.SetInt(TEXT("ActorEntity.Enabled"), 0);
			if (!TestTrue(TEXT("actor entity enable setting is restored before isolated actor setup"), InteropEnabled->GetInt() == 0)
				|| !SetRule(UndoWorld.Get()))
			{
				return;
			}
			// ActorEntity.Enabled gates subsystem creation, not its installed actor-spawn handler.
			UActorEntitySubsystem* SpawnSubsystem = UActorEntitySubsystem::Get(UndoWorld.Get());
			FArrayProperty* SpawnRulesProperty = FindFProperty<FArrayProperty>(SpawnSubsystem->GetClass(), TEXT("ActorEntityRules"));
			TArray<FActorEntityInteropRules>& SpawnRules = *SpawnRulesProperty->ContainerPtrToValuePtr<TArray<FActorEntityInteropRules>>(SpawnSubsystem);
			SpawnRules[0].ActorEntityConsidered = EConsideredForActorEntityInterop::No;
			verse::simulation_entity* Simulation = ASimulationEntity::GetRootSimulationEntity(UndoWorld.Get());
			if (!TestTrue(TEXT("isolated Game world owns its initialized non-PIE simulation"), UndoWorld->WorldType == EWorldType::Game
				&& !UndoWorld->GetOutermost()->HasAnyPackageFlags(PKG_PlayInEditor | PKG_ContainsScript | PKG_CompiledIn)
				&& Simulation && Simulation->GetWorld() == UndoWorld.Get()))
			{
				return;
			}
			FActorSpawnParameters Params;
			Params.ObjectFlags = RF_Transactional;
			TStrongObjectPtr<ACharacter> Actor(UndoWorld->SpawnActor<ACharacter>(ACharacter::StaticClass(), FVector(5200.0, 0.0, 1000.0), FRotator::ZeroRotator, Params));
			if (!TestNotNull(TEXT("local transactional actor for scene-only undo"), Actor.Get()))
			{
				return;
			}
			ON_SCOPE_EXIT
			{
				Actor->Destroy();
			};
			Actor->GetCharacterMovement()->SetComponentTickEnabled(false);
			if (!TestTrue(TEXT("isolated transactional actor has no automatic interop owner"), !Actor->FindComponentByClass<UActorEntityComponent>()))
			{
				return;
			}
			TStrongObjectPtr<verse::entity> Retained(FEntityAutomationAccess::CreateEntity(Simulation));
			TStrongObjectPtr<UActorEntityComponent> Owner(NewObject<UActorEntityComponent>(Actor.Get()));
			TStrongObjectPtr<USceneComponent> Scene(NewObject<USceneComponent>(Actor.Get(), NAME_None, RF_Transactional));
			UActorEntitySubsystem* Subsystem = UActorEntitySubsystem::Get(Actor.Get());
			if (!TestTrue(TEXT("transaction fixture retains actor, interop owner, entity and plain scene"), Retained.IsValid() && Owner.IsValid() && Scene.IsValid()
				&& Subsystem && Scene->GetClass() == USceneComponent::StaticClass() && Actor->SetRootComponent(Scene.Get())))
			{
				return;
			}
			ON_SCOPE_EXIT
			{
				if (IsValid(Scene.Get()))
				{
					Scene->DestroyComponent();
				}
				if (IsValid(Owner.Get()))
				{
					Owner->DestroyComponent();
				}
			};
			Actor->AddInstanceComponent(Scene.Get());
			Scene->SetWorldLocation(FVector(5300.0, 100.0, 1100.0));
			Scene->RegisterComponent();
			Owner->SetRootEntity(Retained.Get());
			Owner->SetRemoveEntityOnDestruction(false);
			verse::transform_component* Transform = Retained->CreateComponentNative<verse::transform_component>();
			if (!TestTrue(TEXT("prepared scene is created, registered, transactional and non-PIE"), Transform && Scene->HasBeenCreated() && Scene->IsRegistered()
				&& Actor->GetWorld() == UndoWorld.Get() && Scene->GetWorld() == UndoWorld.Get() && Owner->GetWorld() == UndoWorld.Get()
				&& Retained->GetWorld() == UndoWorld.Get() && Transform->GetWorld() == UndoWorld.Get()
				&& !Scene->IsBeingDestroyed() && Scene->CreationMethod == EComponentCreationMethod::Instance
				&& Scene->HasAnyFlags(RF_Transactional) && Actor->HasAnyFlags(RF_Transactional)
				&& !Scene->GetOutermost()->HasAnyPackageFlags(PKG_PlayInEditor | PKG_ContainsScript | PKG_CompiledIn)
				&& Actor->GetRootComponent() == Scene.Get() && Actor->GetInstanceComponents().Contains(Scene.Get())))
			{
				return;
			}
			Transform->SetPredictsTransformAccessPolicies(UE::EPredictsTransformAccessPolicy::Proceed, UE::EPredictsTransformAccessPolicy::Skip);
			ReadOverride = 2;
			WriteOverride = 2;
			// Undo can register the owner; exclude automatic transform bridges so this tests the retained factory.
			if (!SetRule(UndoWorld.Get(), true))
			{
				return;
			}
			TSharedPtr<FActorEntityBridge> Bridge = CreateTransformBridge(Actor.Get(), Retained.Get(), Owner.Get());
			if (!Bridge)
			{
				return;
			}
			ON_SCOPE_EXIT
			{
				Bridge->UnBind();
			};
			Bridge->Bind();
			if (!TestTrue(TEXT("same retained factory initially installed its scene callback and physical binding"), Scene->TransformUpdated.IsBoundToObject(Bridge.Get())
				&& Subsystem->IsTransformBridgedTo(*Transform, *Scene.Get())))
			{
				return;
			}
			// The network probe supplies a real client-predicts context only; policy gates are context-wide, with no isolated-world history claim.
			AddExpectedError(TEXT("can't read the transform of"), EAutomationExpectedErrorFlags::Contains, 5);
			AddExpectedError(TEXT("can't write the transform of"), EAutomationExpectedErrorFlags::Contains, 12);
			if (!CheckTransformAccess(Transform, 2, 2))
			{
				return;
			}
			Scene->ComponentTags.Add(TEXT("BeforeSceneUndo"));
			const TArray<FName> OriginalTags = Scene->ComponentTags;
			TArray<FName> DestroyedTags = OriginalTags;
			DestroyedTags.Add(TEXT("CapturedSceneDestruction"));
			TWeakObjectPtr<USceneComponent> OriginalScene(Scene.Get());
			TWeakObjectPtr<UActorEntityComponent> OriginalOwner(Owner.Get());
			const FActorEntityBridge* OriginalBridge = Bridge.Get();
			const auto SameRetainedScope = [&]()
			{
				return Actor.IsValid() && !Actor->IsActorBeingDestroyed() && Owner.IsValid() && !Owner->IsBeingDestroyed()
					&& OriginalOwner.Get() == Owner.Get() && Owner->GetOwner() == Actor.Get() && Owner->GetRootEntity() == Retained.Get()
					&& Retained.IsValid() && Retained->GetComponentByType<verse::transform_component>() == Transform && Bridge.Get() == OriginalBridge;
			};
			// This prepared Game-world transaction exercises real Apply callbacks, not Slate, category paste or editor interop opt-in.
			FTransaction Transaction(TEXT("TransformBridgeSceneUndoUnit"), FText::FromString(TEXT("Destroy only the bridged scene component")), true);
			{
				TGuardValue<ITransaction*> Capture(GUndo, &Transaction);
				Transaction.BeginOperation();
				ON_SCOPE_EXIT
				{
					Transaction.EndOperation();
				};
				if (!TestTrue(TEXT("scene owner actor was captured by the owned transaction"), Actor->Modify(false))
					|| !TestTrue(TEXT("the same bridged scene was captured by the owned transaction"), Scene->Modify(false)))
				{
					return;
				}
				Scene->ComponentTags = DestroyedTags;
				Scene->DestroyComponent();
				Transaction.Finalize();
			}
			if (!TestTrue(TEXT("scene-only destruction retained actor, owner, bridge and transform identities"), SameRetainedScope()
				&& !IsValid(Scene.Get()) && Scene->IsBeingDestroyed() && !Scene->HasBeenCreated() && !Scene->IsRegistered()
				&& OriginalScene.Get() == nullptr && !Actor->GetInstanceComponents().Contains(Scene.Get()))
				|| !TestTrue(TEXT("nontransient owned transaction retained the exact scene without PIE references"), Transaction.ContainsObject(Scene.Get())
					&& !Transaction.ContainsPieObjects() && !Transaction.IsTransient())
				|| !TestTrue(TEXT("scene capture restored global transaction state"), !GUndo && !GIsTransacting))
			{
				return;
			}
			bool bDestroyedReleased = TestFalse(TEXT("destroyed transactional scene physically removed its retained factory callback"), Scene->TransformUpdated.IsBoundToObject(Bridge.Get()));
			bDestroyedReleased &= TestFalse(TEXT("destroyed transactional scene removed its physical binding"), Subsystem->IsTransformBridgedTo(*Transform, *Scene.Get()));
			const bool bDestroyedPolicy = CheckTransformAccess(Transform, 0, 2);
			if (!bDestroyedReleased || !bDestroyedPolicy)
			{
				return;
			}
			const auto ApplyOwnedTransaction = [&]()
			{
				if (!TestTrue(TEXT("owned scene apply refuses foreign global transaction state"), !GUndo && !GIsTransacting))
				{
					return false;
				}
				{
					TGuardValue<bool> Applying(GIsTransacting, true);
					Transaction.BeginOperation();
					ON_SCOPE_EXIT
					{
						Transaction.EndOperation();
					};
					Transaction.Apply();
				}
				return TestTrue(TEXT("owned scene apply restored global transaction state"), !GUndo && !GIsTransacting);
			};
			if (!ApplyOwnedTransaction())
			{
				return;
			}
			if (!TestTrue(TEXT("undo resurrected the same scene under the same live actor and interop owner"), SameRetainedScope() && IsValid(Scene.Get())
				&& OriginalScene.Get() == Scene.Get() && Scene->GetOwner() == Actor.Get() && Actor->GetRootComponent() == Scene.Get()
				&& Actor->GetInstanceComponents().Contains(Scene.Get()) && Scene->HasBeenCreated() && !Scene->IsBeingDestroyed()
				&& Scene->HasAnyFlags(RF_Transactional) && Scene->ComponentTags == OriginalTags))
			{
				return;
			}
			bool bUndoBound = TestTrue(TEXT("undo reinstalled the same retained factory callback"), Scene->TransformUpdated.IsBoundToObject(Bridge.Get()));
			bUndoBound &= TestTrue(TEXT("undo restored the same scene's actual physical binding"), Subsystem->IsTransformBridgedTo(*Transform, *Scene.Get()));
			const FTransform BeforeMove = Transform->GetGlobalFTransformDirect();
			const FVector UndoMove(37.0, 11.0, 5.0);
			const FVector SceneBeforeMove = Scene->GetComponentLocation();
			Scene->SetWorldLocation(SceneBeforeMove + UndoMove);
			FTransform ExpectedMirrored = BeforeMove;
			ExpectedMirrored.AddToTranslation(UndoMove);
			bUndoBound &= TestTrue(TEXT("undo-restored scene really moved"), Scene->GetComponentLocation().Equals(SceneBeforeMove + UndoMove));
			bUndoBound &= TestTrue(TEXT("undo-restored physical callback mirrored observable scene movement"), Transform->GetGlobalFTransformDirect().Equals(ExpectedMirrored));
			const bool bUndoPolicy = CheckTransformAccess(Transform, 2, 2);
			if (!bUndoBound || !bUndoPolicy)
			{
				return;
			}
			if (!ApplyOwnedTransaction())
			{
				return;
			}
			// Redo restores garbage state, not DestroyComponent's nonserialized lifecycle flags; Serialize loads creation state even for dead objects.
			if (!TestTrue(TEXT("redo really restored the same scene's dead transactional state"), SameRetainedScope() && !IsValid(Scene.Get())
				&& OriginalScene.Get() == nullptr && Actor->GetRootComponent() != Scene.Get()
				&& Scene->ComponentTags == DestroyedTags && !Actor->GetInstanceComponents().Contains(Scene.Get())))
			{
				return;
			}
			bool bRedoReleased = TestFalse(TEXT("redo-dead scene removed the restored factory callback again"), Scene->TransformUpdated.IsBoundToObject(Bridge.Get()));
			bRedoReleased &= TestFalse(TEXT("redo-dead scene removed the restored physical binding again"), Subsystem->IsTransformBridgedTo(*Transform, *Scene.Get()));
			const bool bRedoPolicy = CheckTransformAccess(Transform, 0, 2);
			if (!bRedoReleased || !bRedoPolicy)
			{
				return;
			}
			// A public UnBind while suspended cancels resurrection, even though this flipping transaction still revives the scene itself.
			Bridge->UnBind();
			Bridge->UnBind();
			if (!ApplyOwnedTransaction())
			{
				return;
			}
			if (!TestTrue(TEXT("undo after explicit cancellation still revives exactly the same scene"), SameRetainedScope() && IsValid(Scene.Get())
				&& OriginalScene.Get() == Scene.Get() && Actor->GetRootComponent() == Scene.Get() && Scene->GetOwner() == Actor.Get()
				&& Actor->GetInstanceComponents().Contains(Scene.Get()) && Scene->HasBeenCreated() && !Scene->IsBeingDestroyed()
				&& Scene->ComponentTags == OriginalTags))
			{
				return;
			}
			bool bCancelled = TestFalse(TEXT("explicit suspended UnBind prevents undo from reattaching its callback"), Scene->TransformUpdated.IsBoundToObject(Bridge.Get()));
			bCancelled &= TestFalse(TEXT("explicit suspended UnBind prevents undo from reclaiming its physical binding"), Subsystem->IsTransformBridgedTo(*Transform, *Scene.Get()));
			const FTransform BeforeCancelledMove = Transform->GetGlobalFTransformDirect();
			const FVector CancelledLocation = Scene->GetComponentLocation() + FVector(43.0, 13.0, 7.0);
			Scene->SetWorldLocation(CancelledLocation);
			bCancelled &= TestTrue(TEXT("explicitly cancelled scene itself still moves"), Scene->GetComponentLocation().Equals(CancelledLocation));
			bCancelled &= TestTrue(TEXT("explicitly cancelled factory no longer mirrors scene movement"), Transform->GetGlobalFTransformDirect().Equals(BeforeCancelledMove));
			const bool bCancelledPolicy = CheckTransformAccess(Transform, 0, 2);
			TestTrue(TEXT("cancelled undo restored native policy without a bridge callback"), bCancelled && bCancelledPolicy);
			TestTrue(TEXT("scene-only transaction leaves no global transaction state"), !GUndo && !GIsTransacting);
			if (!bCancelled || !bCancelledPolicy || !TestTrue(TEXT("owner transaction starts without foreign transaction state"), !GUndo && !GIsTransacting))
			{
				return;
			}

			Owner->SetFlags(RF_Transactional);
			if (!SetRule(UndoWorld.Get(), true))
			{
				return;
			}
			Actor->AddInstanceComponent(Owner.Get());
			Owner->RegisterComponent();
			if (!TestTrue(TEXT("same interop owner is a created registered transactional non-PIE instance"), SameRetainedScope()
				&& Owner->HasBeenCreated() && Owner->IsRegistered() && Owner->CreationMethod == EComponentCreationMethod::Instance
				&& Owner->HasAnyFlags(RF_Transactional) && Owner->GetWorld() == UndoWorld.Get()
				&& !Owner->GetOutermost()->HasAnyPackageFlags(PKG_PlayInEditor | PKG_ContainsScript | PKG_CompiledIn)
				&& Actor->GetInstanceComponents().Contains(Owner.Get()) && OriginalScene.Get() == Scene.Get()
				&& Scene->GetOwner() == Actor.Get() && Actor->GetRootComponent() == Scene.Get()
				&& Scene->HasBeenCreated() && Scene->IsRegistered() && Actor->GetInstanceComponents().Contains(Scene.Get())))
			{
				return;
			}
			Bridge->Bind();
			bool bOwnerBound = TestTrue(TEXT("explicit owner-phase bind attached the same retained factory callback"), Scene->TransformUpdated.IsBoundToObject(Bridge.Get()));
			bOwnerBound &= TestTrue(TEXT("explicit owner-phase bind installed the same actual physical binding"), Subsystem->IsTransformBridgedTo(*Transform, *Scene.Get()));
			const bool bOwnerBoundPolicy = CheckTransformAccess(Transform, 2, 2);
			if (!bOwnerBound || !bOwnerBoundPolicy)
			{
				return;
			}
			Owner->ComponentTags.Add(TEXT("BeforeOwnerUndo"));
			const TArray<FName> OriginalOwnerTags = Owner->ComponentTags;
			TArray<FName> DestroyedOwnerTags = OriginalOwnerTags;
			DestroyedOwnerTags.Add(TEXT("CapturedOwnerDestruction"));
			FTransaction OwnerTransaction(TEXT("TransformBridgeOwnerRedoUnit"), FText::FromString(TEXT("Destroy only the bridged interop owner")), true);
			{
				TGuardValue<ITransaction*> Capture(GUndo, &OwnerTransaction);
				OwnerTransaction.BeginOperation();
				ON_SCOPE_EXIT
				{
					OwnerTransaction.EndOperation();
				};
				if (!TestTrue(TEXT("owner transaction captured the same actor"), Actor->Modify(false))
					|| !TestTrue(TEXT("owner transaction captured the same interop owner"), Owner->Modify(false)))
				{
					return;
				}
				Owner->ComponentTags = DestroyedOwnerTags;
				Owner->DestroyComponent();
				OwnerTransaction.Finalize();
			}
			if (!TestTrue(TEXT("owner destruction kept the same actor scene entity transform and factory alive"), Actor.IsValid() && !Actor->IsActorBeingDestroyed()
				&& IsValid(Scene.Get()) && OriginalScene.Get() == Scene.Get() && Scene->GetOwner() == Actor.Get()
				&& Actor->GetRootComponent() == Scene.Get() && Scene->HasBeenCreated() && Scene->IsRegistered()
				&& Actor->GetInstanceComponents().Contains(Scene.Get()) && Retained.IsValid()
				&& Retained->GetComponentByType<verse::transform_component>() == Transform && Bridge.Get() == OriginalBridge)
				|| !TestTrue(TEXT("real owner destruction invalidated only the same captured owner"), !IsValid(Owner.Get()) && OriginalOwner.Get() == nullptr
					&& Owner->ComponentTags == DestroyedOwnerTags && !Owner->IsRegistered() && !Actor->GetInstanceComponents().Contains(Owner.Get()))
				|| !TestTrue(TEXT("owned owner transaction retained exact actor and owner without PIE references"), OwnerTransaction.ContainsObject(Actor.Get())
					&& OwnerTransaction.ContainsObject(Owner.Get()) && !OwnerTransaction.ContainsPieObjects() && !OwnerTransaction.IsTransient())
				|| !TestTrue(TEXT("owner capture restored global transaction state"), !GUndo && !GIsTransacting))
			{
				return;
			}
			bool bOwnerDestroyedReleased = TestFalse(TEXT("destroyed owner removed the same retained factory callback"), Scene->TransformUpdated.IsBoundToObject(Bridge.Get()));
			bOwnerDestroyedReleased &= TestFalse(TEXT("destroyed owner removed its actual physical binding"), Subsystem->IsTransformBridgedTo(*Transform, *Scene.Get()));
			const bool bOwnerDestroyedPolicy = CheckTransformAccess(Transform, 0, 2);
			if (!bOwnerDestroyedReleased || !bOwnerDestroyedPolicy
				|| !TestTrue(TEXT("owned owner undo refuses foreign global transaction state"), !GUndo && !GIsTransacting))
			{
				return;
			}
			{
				TGuardValue<ITransaction*> ApplyingUndo(GUndo, nullptr);
				TGuardValue<bool> Applying(GIsTransacting, true);
				OwnerTransaction.BeginOperation();
				ON_SCOPE_EXIT
				{
					OwnerTransaction.EndOperation();
				};
				OwnerTransaction.Apply();
			}
			if (!TestTrue(TEXT("owned owner undo restored global transaction state"), !GUndo && !GIsTransacting)
				|| !TestTrue(TEXT("owner undo revived the same live instance with original tags and ownership"), IsValid(Owner.Get()) && OriginalOwner.Get() == Owner.Get()
					&& !Owner->IsBeingDestroyed() && Owner->HasBeenCreated() && Owner->IsRegistered() && Owner->GetOwner() == Actor.Get()
					&& Owner->CreationMethod == EComponentCreationMethod::Instance && Owner->HasAnyFlags(RF_Transactional)
					&& Owner->ComponentTags == OriginalOwnerTags && Actor->GetInstanceComponents().Contains(Owner.Get()))
				|| !TestTrue(TEXT("owner undo left the nonserialized root entity cleared"), Owner->GetRootEntity() == nullptr))
			{
				return;
			}
			// RootEntity is not transaction-serialized.
			Owner->SetRootEntity(Retained.Get());
			if (!TestTrue(TEXT("caller reconstructed the same retained root after owner undo"), SameRetainedScope() && IsValid(Scene.Get())
				&& OriginalScene.Get() == Scene.Get() && Actor->GetRootComponent() == Scene.Get() && Scene->GetOwner() == Actor.Get()))
			{
				return;
			}
			Bridge->Bind();
			bool bOwnerUndoBound = TestTrue(TEXT("explicit post-owner-undo bind restored the same retained factory callback"), Scene->TransformUpdated.IsBoundToObject(Bridge.Get()));
			bOwnerUndoBound &= TestTrue(TEXT("explicit post-owner-undo bind restored the actual physical binding"), Subsystem->IsTransformBridgedTo(*Transform, *Scene.Get()));
			const bool bOwnerUndoPolicy = CheckTransformAccess(Transform, 2, 2);
			if (!bOwnerUndoBound || !bOwnerUndoPolicy
				|| !TestTrue(TEXT("owned owner redo refuses foreign global transaction state"), !GUndo && !GIsTransacting))
			{
				return;
			}
			{
				TGuardValue<ITransaction*> ApplyingUndo(GUndo, nullptr);
				TGuardValue<bool> Applying(GIsTransacting, true);
				OwnerTransaction.BeginOperation();
				ON_SCOPE_EXIT
				{
					OwnerTransaction.EndOperation();
				};
				OwnerTransaction.Apply();
			}
			if (!TestTrue(TEXT("owned owner redo restored global transaction state"), !GUndo && !GIsTransacting)
				|| !TestTrue(TEXT("owner redo kept the same actor scene entity transform and factory alive"), Actor.IsValid() && !Actor->IsActorBeingDestroyed()
					&& IsValid(Scene.Get()) && OriginalScene.Get() == Scene.Get() && Scene->GetOwner() == Actor.Get()
					&& Actor->GetRootComponent() == Scene.Get() && Scene->HasBeenCreated() && Scene->IsRegistered()
					&& Actor->GetInstanceComponents().Contains(Scene.Get()) && Retained.IsValid()
					&& Retained->GetComponentByType<verse::transform_component>() == Transform && Bridge.Get() == OriginalBridge)
				|| !TestTrue(TEXT("redo restored the same owner's dead state and destroyed tags"), !IsValid(Owner.Get()) && OriginalOwner.Get() == nullptr
					&& Owner->ComponentTags == DestroyedOwnerTags && !Actor->GetInstanceComponents().Contains(Owner.Get())))
			{
				return;
			}
			bool bDeadOwnerReleased = TestFalse(TEXT("redo-dead owner removed the restored factory callback again"), Scene->TransformUpdated.IsBoundToObject(Bridge.Get()));
			bDeadOwnerReleased &= TestFalse(TEXT("redo-dead owner removed the restored physical binding again"), Subsystem->IsTransformBridgedTo(*Transform, *Scene.Get()));
			const FTransform BeforeDeadOwnerMove = Transform->GetGlobalFTransformDirect();
			const FVector DeadOwnerLocation = Scene->GetComponentLocation() + FVector(47.0, 17.0, 9.0);
			Scene->SetWorldLocation(DeadOwnerLocation);
			bDeadOwnerReleased &= TestTrue(TEXT("same surviving scene really moved after owner redo"), Scene->GetComponentLocation().Equals(DeadOwnerLocation));
			bDeadOwnerReleased &= TestTrue(TEXT("redo-dead owner's retained factory no longer mirrors scene movement"), Transform->GetGlobalFTransformDirect().Equals(BeforeDeadOwnerMove));
			const bool bDeadOwnerPolicy = CheckTransformAccess(Transform, 0, 2);
			TestTrue(TEXT("owner redo restored native policy without a bridge callback or movement mirror"), bDeadOwnerReleased && bDeadOwnerPolicy);
			if (!bDeadOwnerReleased || !bDeadOwnerPolicy)
			{
				return;
			}

			TStrongObjectPtr<UActorEntityComponent> TeardownOwner(NewObject<UActorEntityComponent>(Actor.Get()));
			TeardownOwner->SetRootEntity(Retained.Get());
			TeardownOwner->SetRemoveEntityOnDestruction(false);
			TSharedPtr<FActorEntityBridge> TeardownBridge = CreateTransformBridge(Actor.Get(), Retained.Get(), TeardownOwner.Get());
			if (!TeardownBridge)
			{
				return;
			}
			ON_SCOPE_EXIT
			{
				TeardownBridge->UnBind();
			};
			TeardownBridge->Bind();
			if (!TestTrue(TEXT("isolated subsystem teardown starts with the same physically bridged transform"), Retained->GetComponentByType<verse::transform_component>() == Transform
				&& Subsystem->IsTransformBridgedTo(*Transform, *Scene.Get()) && Scene->TransformUpdated.IsBoundToObject(TeardownBridge.Get()))
				|| !CheckTransformAccess(Transform, 2, 2))
			{
				return;
			}
			const FTransform BeforeTeardownControl = Transform->GetGlobalFTransformDirect();
			const FVector TeardownControlMove(53.0, 19.0, 11.0);
			const FVector TeardownControlLocation = Scene->GetComponentLocation() + TeardownControlMove;
			Scene->SetWorldLocation(TeardownControlLocation);
			FTransform ExpectedTeardownControl = BeforeTeardownControl;
			ExpectedTeardownControl.AddToTranslation(TeardownControlMove);
			if (!TestTrue(TEXT("scene really moved before subsystem teardown"), Scene->GetComponentLocation().Equals(TeardownControlLocation))
				|| !TestTrue(TEXT("retained factory mirrors scene movement before subsystem teardown"), Transform->GetGlobalFTransformDirect().Equals(ExpectedTeardownControl)))
			{
				return;
			}
			Subsystem->Deinitialize();
			TestFalse(TEXT("deinitialized subsystem removed the retained factory callback"), Scene->TransformUpdated.IsBoundToObject(TeardownBridge.Get()));
			const FTransform BeforeTeardownMove = Transform->GetGlobalFTransformDirect();
			const FVector TeardownLocation = Scene->GetComponentLocation() + FVector(59.0, 23.0, 13.0);
			Scene->SetWorldLocation(TeardownLocation);
			TestTrue(TEXT("scene really moved after subsystem teardown"), Scene->GetComponentLocation().Equals(TeardownLocation));
			TestTrue(TEXT("deinitialized subsystem no longer mirrors scene movement"), Transform->GetGlobalFTransformDirect().Equals(BeforeTeardownMove));
			if (!TestFalse(TEXT("deinitialized subsystem admits no physical bridge"), Subsystem->IsTransformBridgedTo(*Transform, *Scene.Get()))
				|| !CheckTransformAccess(Transform, 0, 2))
			{
				return;
			}
			TeardownBridge->UnBind();
			TeardownBridge->UnBind();
			TeardownBridge->Bind();
			TestFalse(TEXT("closed subsystem rejects a new callback after late unbind"), Scene->TransformUpdated.IsBoundToObject(TeardownBridge.Get()));
			CheckTransformAccess(Transform, 0, 2);
		});

		It("destroyed scene components release only their own transform claims", [this]()
		{
			if (!SetUpWorlds())
			{
				return;
			}
			UE::Cadence::Tests::FScopedGWorld Scope(Fixture.ClientContext.World);
			Fixture.CVars.SetInt(TEXT("ActorEntity.Enabled"), 0);
			for (const TCHAR* Name : {TEXT("SceneGraph.Predicts.TransformRead"), TEXT("SceneGraph.Predicts.TransformWrite"),
				TEXT("SceneGraph.Predicts.TransformBridgeRead"), TEXT("SceneGraph.Predicts.TransformBridgeWrite")})
			{
				Fixture.CVars.SetInt(Name, 0);
				const IConsoleVariable* Policy = IConsoleManager::Get().FindConsoleVariable(Name);
				if (!TestTrue(FString::Printf(TEXT("scene-lifetime policy %s applied"), Name), Policy && Policy->GetInt() == 0))
				{
					return;
				}
			}
			TStrongObjectPtr<ACharacter> Actor(Fixture.ClientContext.World->SpawnActor<ACharacter>(ACharacter::StaticClass(), FVector(4000.0, 0.0, 1000.0), FRotator::ZeroRotator));
			if (!TestNotNull(TEXT("separate local actor for scene destruction"), Actor.Get()))
			{
				return;
			}
			ON_SCOPE_EXIT
			{
				Actor->Destroy();
			};
			Actor->GetCharacterMovement()->SetComponentTickEnabled(false);
			TStrongObjectPtr<verse::entity> Retained(CreateIsolatedClientEntity());
			TStrongObjectPtr<UActorEntityComponent> Owner(NewObject<UActorEntityComponent>(Actor.Get()));
			UActorEntitySubsystem* Subsystem = UActorEntitySubsystem::Get(Actor.Get());
			if (!TestTrue(TEXT("retained entity, same interop owner and subsystem exist"), Retained.IsValid() && Owner.IsValid() && Subsystem))
			{
				return;
			}
			Owner->SetRootEntity(Retained.Get());
			Owner->SetRemoveEntityOnDestruction(false);
			verse::transform_component* Transform = Retained->CreateComponentNative<verse::transform_component>();
			if (!TestNotNull(TEXT("retained transform for scene claims"), Transform))
			{
				return;
			}

			Transform->SetPredictsTransformAccessPolicies(UE::EPredictsTransformAccessPolicy::Proceed, UE::EPredictsTransformAccessPolicy::Skip);

			// Each factory snapshots the physical root at construction, not the actor's future root.
			USceneComponent* FirstScene = NewObject<USceneComponent>(Actor.Get());
			TWeakObjectPtr<USceneComponent> WeakFirstScene(FirstScene);
			ON_SCOPE_EXIT
			{
				if (USceneComponent* Component = WeakFirstScene.Get())
				{
					Component->DestroyComponent();
				}
			};
			if (!TestTrue(TEXT("first plain scene becomes the local root"), FirstScene && Actor->SetRootComponent(FirstScene)))
			{
				return;
			}
			FirstScene->SetWorldLocation(FVector(4100.0, 100.0, 1100.0));
			FirstScene->RegisterComponent();
			ReadOverride = 2;
			WriteOverride = 0;
			if (!SetRule(Fixture.ClientContext.World))
			{
				return;
			}
			TSharedPtr<FActorEntityBridge> First = CreateTransformBridge(Actor.Get(), Retained.Get(), Owner.Get());
			if (!First)
			{
				return;
			}
			ON_SCOPE_EXIT
			{
				First->UnBind();
			};
			First->Bind();
			if (!TestTrue(TEXT("first created plain scene has a physical bridge and callback"), FirstScene->HasBeenCreated() && FirstScene->IsRegistered()
				&& FirstScene->GetClass() == USceneComponent::StaticClass() && Subsystem->IsTransformBridgedTo(*Transform, *FirstScene)
				&& FirstScene->TransformUpdated.IsBoundToObject(First.Get())))
			{
				return;
			}
			AddExpectedError(TEXT("can't read the transform of"), EAutomationExpectedErrorFlags::Contains, 7);
			AddExpectedError(TEXT("can't write the transform of"), EAutomationExpectedErrorFlags::Contains, 8);
			if (!CheckTransformAccess(Transform, 2, 0))
			{
				return;
			}

			USceneComponent* SecondScene = NewObject<USceneComponent>(Actor.Get());
			TWeakObjectPtr<USceneComponent> WeakSecondScene(SecondScene);
			ON_SCOPE_EXIT
			{
				if (USceneComponent* Component = WeakSecondScene.Get())
				{
					Component->DestroyComponent();
				}
			};
			if (!TestTrue(TEXT("replacement plain root installed without destroying the old root"), SecondScene && Actor->SetRootComponent(SecondScene)))
			{
				return;
			}
			SecondScene->SetWorldLocation(FVector(4200.0, 200.0, 1200.0));
			SecondScene->RegisterComponent();
			if (!TestTrue(TEXT("root replacement alone preserves the former root's physical claim"), IsValid(FirstScene) && !FirstScene->IsBeingDestroyed()
				&& Actor->GetRootComponent() == SecondScene && Subsystem->IsTransformBridgedTo(*Transform, *FirstScene)
				&& FirstScene->TransformUpdated.IsBoundToObject(First.Get())) || !CheckTransformAccess(Transform, 2, 0))
			{
				return;
			}
			ReadOverride = 0;
			WriteOverride = 2;
			if (!SetRule(Fixture.ClientContext.World))
			{
				return;
			}
			TSharedPtr<FActorEntityBridge> Second = CreateTransformBridge(Actor.Get(), Retained.Get(), Owner.Get());
			if (!Second)
			{
				return;
			}
			ON_SCOPE_EXIT
			{
				Second->UnBind();
			};
			Second->Bind();
			if (!TestTrue(TEXT("two distinct scenes share the same live owner and target"), Subsystem->IsTransformBridgedTo(*Transform, *FirstScene)
				&& Subsystem->IsTransformBridgedTo(*Transform, *SecondScene) && FirstScene->TransformUpdated.IsBoundToObject(First.Get())
				&& SecondScene->TransformUpdated.IsBoundToObject(Second.Get())) || !CheckTransformAccess(Transform, 2, 2))
			{
				return;
			}

			// Keep both bridge shared pointers alive: only the component's ordinary destruction can release this claim.
			FirstScene->DestroyComponent();
			if (!TestTrue(TEXT("ordinary destruction ends the former scene, not its owner or entity"), FirstScene->IsBeingDestroyed()
				&& !IsValid(FirstScene) && Actor.IsValid() && !Actor->IsActorBeingDestroyed() && Owner.IsValid() && !Owner->IsBeingDestroyed()
				&& Retained.IsValid() && Owner->GetRootEntity() == Retained.Get() && Retained->GetComponentByType<verse::transform_component>() == Transform))
			{
				return;
			}
			bool bFirstSceneReleased = TestFalse(TEXT("destroyed former scene no longer has a physical bridge"), Subsystem->IsTransformBridgedTo(*Transform, *FirstScene));
			bFirstSceneReleased &= TestFalse(TEXT("destroyed former scene lost its callback"), FirstScene->TransformUpdated.IsBoundToObject(First.Get()));
			bFirstSceneReleased &= TestTrue(TEXT("surviving scene retains its physical bridge and callback"), Subsystem->IsTransformBridgedTo(*Transform, *SecondScene)
				&& SecondScene->TransformUpdated.IsBoundToObject(Second.Get()));
			// Run the policy oracle even if callback cleanup failed, so a lifecycle-disabled counterfactual reaches the stale-floor assertion.
			const bool bFirstSceneAccessCompleted = CheckTransformAccess(Transform, 0, 2);
			if (!bFirstSceneReleased || !bFirstSceneAccessCompleted)
			{
				return;
			}
			First->UnBind();
			First->UnBind();
			if (!CheckTransformAccess(Transform, 0, 2))
			{
				return;
			}
			SecondScene->DestroyComponent();
			if (!TestTrue(TEXT("last ordinary scene dies while actor, owner and entity survive"), SecondScene->IsBeingDestroyed() && !IsValid(SecondScene)
				&& Actor.IsValid() && !Actor->IsActorBeingDestroyed() && Owner.IsValid() && !Owner->IsBeingDestroyed()
				&& Retained.IsValid() && Owner->GetRootEntity() == Retained.Get()))
			{
				return;
			}
			bool bLastSceneReleased = TestFalse(TEXT("last destroyed scene has no physical bridge"), Subsystem->IsTransformBridgedTo(*Transform, *SecondScene));
			bLastSceneReleased &= TestFalse(TEXT("last destroyed scene lost its callback"), SecondScene->TransformUpdated.IsBoundToObject(Second.Get()));
			const bool bLastSceneAccessCompleted = CheckTransformAccess(Transform, 0, 2);
			if (!bLastSceneReleased || !bLastSceneAccessCompleted)
			{
				return;
			}
			FirstScene = nullptr;
			SecondScene = nullptr;

			// A separate never-created, unregistered scene exercises BeginDestroy without OnComponentDestroyed.
			USceneComponent* CollectableScene = NewObject<USceneComponent>(Actor.Get());
			TWeakObjectPtr<USceneComponent> WeakCollectableScene(CollectableScene);
			ON_SCOPE_EXIT
			{
				if (USceneComponent* Component = WeakCollectableScene.Get())
				{
					Component->DestroyComponent();
				}
			};
			if (!TestTrue(TEXT("never-created scene becomes the local root"), CollectableScene && Actor->SetRootComponent(CollectableScene)))
			{
				return;
			}
			CollectableScene->SetWorldLocation(FVector(4300.0, 300.0, 1300.0));
			ReadOverride = 2;
			WriteOverride = 1;
			if (!SetRule(Fixture.ClientContext.World))
			{
				return;
			}
			TSharedPtr<FActorEntityBridge> Collected = CreateTransformBridge(Actor.Get(), Retained.Get(), Owner.Get());
			if (!Collected)
			{
				return;
			}
			ON_SCOPE_EXIT
			{
				Collected->UnBind();
			};
			Collected->Bind();
			if (!TestTrue(TEXT("never-created unregistered scene has a physical bridge and callback"), !CollectableScene->HasBeenCreated()
				&& !CollectableScene->IsRegistered() && Subsystem->IsTransformBridgedTo(*Transform, *CollectableScene)
				&& CollectableScene->TransformUpdated.IsBoundToObject(Collected.Get())) || !CheckTransformAccess(Transform, 2, 1))
			{
				return;
			}
			Actor->SetRootComponent(nullptr);
			Actor->RemoveOwnedComponent(CollectableScene);
			if (!TestTrue(TEXT("detaching ownership is not scene destruction"), !CollectableScene->HasBeenCreated() && !CollectableScene->IsRegistered()
				&& !CollectableScene->IsBeingDestroyed() && !CollectableScene->HasAnyFlags(GARBAGE_COLLECTION_KEEPFLAGS)
				&& Subsystem->IsTransformBridgedTo(*Transform, *CollectableScene)) || !CheckTransformAccess(Transform, 2, 1))
			{
				return;
			}
			CollectableScene = nullptr;
			// Preserve every active world; only the detached scene should become unreachable in this route.
			TArray<TStrongObjectPtr<UWorld>> ActiveWorlds;
			for (const FWorldContext& Context : GEngine->GetWorldContexts())
			{
				if (UWorld* World = Context.World())
				{
					ActiveWorlds.Emplace(World);
				}
			}
			CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS, true);
			if (!TestTrue(TEXT("never-created scene was collected while actor, owner and entity survived"), WeakCollectableScene.Get() == nullptr
				&& Actor.IsValid() && !Actor->IsActorBeingDestroyed() && Owner.IsValid() && !Owner->IsBeingDestroyed()
				&& Retained.IsValid() && Owner->GetRootEntity() == Retained.Get() && Retained->GetComponentByType<verse::transform_component>() == Transform)
				|| !CheckTransformAccess(Transform, 0, 2))
			{
				return;
			}

			USceneComponent* NewScene = NewObject<USceneComponent>(Actor.Get());
			TWeakObjectPtr<USceneComponent> WeakNewScene(NewScene);
			ON_SCOPE_EXIT
			{
				if (USceneComponent* Component = WeakNewScene.Get())
				{
					Component->DestroyComponent();
				}
			};
			if (!TestTrue(TEXT("new scene replaces all dead scenes"), NewScene && Actor->SetRootComponent(NewScene)))
			{
				return;
			}
			NewScene->SetWorldLocation(FVector(4400.0, 400.0, 1400.0));
			NewScene->RegisterComponent();
			ReadOverride = 1;
			WriteOverride = 0;
			if (!SetRule(Fixture.ClientContext.World))
			{
				return;
			}
			TSharedPtr<FActorEntityBridge> NewBridge = CreateTransformBridge(Actor.Get(), Retained.Get(), Owner.Get());
			if (!NewBridge)
			{
				return;
			}
			ON_SCOPE_EXIT
			{
				NewBridge->UnBind();
			};
			NewBridge->Bind();
			if (!TestTrue(TEXT("new scene has a physical bridge and callback"), Subsystem->IsTransformBridgedTo(*Transform, *NewScene)
				&& NewScene->TransformUpdated.IsBoundToObject(NewBridge.Get())) || !CheckTransformAccess(Transform, 1, 0))
			{
				return;
			}
			First->UnBind();
			First->UnBind();
			Second->UnBind();
			Second->UnBind();
			Collected->UnBind();
			Collected->UnBind();
			if (!TestTrue(TEXT("late releases leave the new physical binding and callback intact"), Subsystem->IsTransformBridgedTo(*Transform, *NewScene)
				&& NewScene->TransformUpdated.IsBoundToObject(NewBridge.Get())) || !CheckTransformAccess(Transform, 1, 0))
			{
				return;
			}
			NewScene->DestroyComponent();
			CheckTransformAccess(Transform, 0, 2);
		});

		It("prepared editor undo permits a second actor entity component teardown", [this]()
		{
			if (!SetUpWorlds())
			{
				return;
			}
			if (!TestTrue(TEXT("owned transaction starts on the game thread without an active transaction"), IsInGameThread() && !GUndo && !GIsTransacting))
			{
				return;
			}
			Fixture.CVars.SetInt(TEXT("ActorEntity.Enabled"), 0);
			const UWorld::InitializationValues Initialization = UWorld::InitializationValues().AllowAudioPlayback(false).RequiresHitProxies(false)
				.CreatePhysicsScene(false).CreateNavigation(false).CreateAISystem(false).ShouldSimulatePhysics(false).CreateFXSystem(false);
			TStrongObjectPtr<UWorld> EditorWorld(UWorld::CreateWorld(EWorldType::Editor, false, NAME_None, nullptr, false, SP_NumPlatforms, &Initialization));
			if (!TestNotNull(TEXT("isolated editor world for transactional component teardown"), EditorWorld.Get()))
			{
				return;
			}
			GEngine->CreateNewWorldContext(EWorldType::Editor).SetCurrentWorld(EditorWorld.Get());
			UE::Cadence::Tests::FScopedGWorld Scope(EditorWorld.Get());
			ON_SCOPE_EXIT
			{
				EditorWorld->DestroyWorld(false);
				GEngine->DestroyWorldContext(EditorWorld.Get());
			};
			FActorSpawnParameters Params;
			Params.ObjectFlags = RF_Transactional;
			AActor* Actor = EditorWorld->SpawnActor<AActor>(AActor::StaticClass(), FTransform::Identity, Params);
			if (!TestNotNull(TEXT("native actor in the isolated editor world"), Actor))
			{
				return;
			}
			TStrongObjectPtr<UActorEntityComponent> Owner(NewObject<UActorEntityComponent>(Actor));
			if (!TestNotNull(TEXT("component for prepared editor undo"), Owner.Get())
				|| !TestFalse(TEXT("new interop component is initially nontransactional"), Owner->HasAnyFlags(RF_Transactional)))
			{
				return;
			}
			// This unit fixture prepares the flag that stock Tags category paste promotes, without driving Slate.
			Owner->SetFlags(RF_Transactional);
			Actor->AddInstanceComponent(Owner.Get());
			Owner->RegisterComponent();
			if (!TestTrue(TEXT("prepared component is created, registered and eligible for a non-PIE editor transaction"),
				EditorWorld->WorldType == EWorldType::Editor && Owner->GetWorld() == EditorWorld.Get() && Owner->GetOwner() == Actor
				&& !Owner->GetOutermost()->HasAnyPackageFlags(PKG_PlayInEditor | PKG_ContainsScript | PKG_CompiledIn)
				&& Owner->HasAnyFlags(RF_Transactional) && Actor->HasAnyFlags(RF_Transactional)
				&& Owner->CreationMethod == EComponentCreationMethod::Instance && Owner->HasBeenCreated() && Owner->IsRegistered()
				&& !Owner->IsBeingDestroyed() && !Owner->GetRootEntity()))
			{
				return;
			}
			Owner->ComponentTags.Add(TEXT("BeforeUndo"));
			const TArray<FName> OriginalTags = Owner->ComponentTags;
			TWeakObjectPtr<UActorEntityComponent> OriginalOwner(Owner.Get());
			int32 BaseDestructions = 0;
			const FDelegateHandle DestructionHandle = UE::Engine::OnGameThreadComponentDestructionStarted().AddLambda(
				[&Owner, &BaseDestructions](UActorComponent& Component)
				{
					if (&Component == Owner.Get())
					{
						++BaseDestructions;
					}
				});
			ON_SCOPE_EXIT
			{
				UE::Engine::OnGameThreadComponentDestructionStarted().Remove(DestructionHandle);
			};
			FTransaction Transaction(TEXT("ActorEntityUndoUnit"), FText::FromString(TEXT("Destroy prepared actor entity component")), true);
			{
				TGuardValue<ITransaction*> Capture(GUndo, &Transaction);
				Transaction.BeginOperation();
				ON_SCOPE_EXIT
				{
					Transaction.EndOperation();
				};
				if (!TestTrue(TEXT("native owner actor was captured by the owned transaction"), Actor->Modify(false))
					|| !TestTrue(TEXT("prepared component was captured by the owned transaction"), Owner->Modify(false)))
				{
					return;
				}
				Owner->ComponentTags.Add(TEXT("AfterCapture"));
				Owner->DestroyComponent();
				Transaction.Finalize();
			}
			if (!TestTrue(TEXT("first destruction reached base teardown before undo"), !IsValid(Owner.Get()) && Owner->IsBeingDestroyed()
				&& !Owner->HasBeenCreated() && !Owner->IsRegistered() && BaseDestructions == 1 && OriginalOwner.Get() == nullptr
				&& !Actor->GetInstanceComponents().Contains(Owner.Get()))
				|| !TestTrue(TEXT("finalized owned transaction retained the component change without PIE references"), Transaction.ContainsObject(Owner.Get())
					&& !Transaction.ContainsPieObjects() && !Transaction.IsTransient())
				|| !TestTrue(TEXT("transaction capture restored global state"), !GUndo && !GIsTransacting))
			{
				return;
			}
			{
				TGuardValue<bool> Applying(GIsTransacting, true);
				Transaction.BeginOperation();
				ON_SCOPE_EXIT
				{
					Transaction.EndOperation();
				};
				Transaction.Apply();
			}
			if (!TestTrue(TEXT("serialized undo revived the same component with base creation state restored"), IsValid(Owner.Get())
				&& OriginalOwner.Get() == Owner.Get() && Actor->FindComponentByClass<UActorEntityComponent>() == Owner.Get()
				&& Actor->GetInstanceComponents().Contains(Owner.Get()) && Owner->GetOwner() == Actor
				&& Owner->HasBeenCreated() && !Owner->IsBeingDestroyed())
				|| !TestTrue(TEXT("undo restored the serialized component tags"), Owner->ComponentTags == OriginalTags))
			{
				return;
			}
			const int32 DestructionsBeforeSecond = BaseDestructions;
			Owner->DestroyComponent();
			TestTrue(TEXT("second destruction ends the revived component lifetime"), !IsValid(Owner.Get()) && Owner->IsBeingDestroyed());
			TestFalse(TEXT("second destruction clears restored base creation state"), Owner->HasBeenCreated());
			TestEqual(TEXT("second destruction emits one base destruction notification"), BaseDestructions - DestructionsBeforeSecond, 1);
			TestTrue(TEXT("owned transaction apply restored global state"), !GUndo && !GIsTransacting);
		});

		It("unreachable owner cleanup releases retained transform claims", [this]()
		{
			if (!SetUpWorlds())
			{
				return;
			}
			UE::Cadence::Tests::FScopedGWorld Scope(Fixture.ClientContext.World);
			Fixture.CVars.SetInt(TEXT("ActorEntity.Enabled"), 0);
			Fixture.CVars.SetInt(TEXT("SceneGraph.Predicts.TransformRead"), 0);
			Fixture.CVars.SetInt(TEXT("SceneGraph.Predicts.TransformWrite"), 0);
			Fixture.CVars.SetInt(TEXT("SceneGraph.Predicts.TransformBridgeRead"), 0);
			Fixture.CVars.SetInt(TEXT("SceneGraph.Predicts.TransformBridgeWrite"), 0);
			ReadOverride = 2;
			WriteOverride = 0;
			if (!SetRule(Fixture.ClientContext.World))
			{
				return;
			}
			ACharacter* Actor = Fixture.ClientContext.World->SpawnActor<ACharacter>(ACharacter::StaticClass(), FVector(4000.0, 0.0, 1000.0), FRotator::ZeroRotator);
			if (!TestNotNull(TEXT("local actor for unreachable-owner teardown"), Actor))
			{
				return;
			}
			ON_SCOPE_EXIT
			{
				Actor->Destroy();
			};
			TStrongObjectPtr<verse::entity> Retained(CreateIsolatedClientEntity());
			UActorEntityComponent* Owner = NewObject<UActorEntityComponent>(Actor);
			UActorEntityComponent* SurvivorOwner = ClientCharacter->FindComponentByClass<UActorEntityComponent>();
			if (!TestTrue(TEXT("retained sibling entity and actual owners exist"), Retained.Get() && Owner && SurvivorOwner))
			{
				return;
			}
			Owner->SetRootEntity(Retained.Get());
			Owner->SetRemoveEntityOnDestruction(false);
			Owner->OnComponentCreated();
			verse::transform_component* Transform = Retained->GetComponentByType<verse::transform_component>();
			if (!TestNotNull(TEXT("real component creation bound a transform"), Transform))
			{
				return;
			}
			TSharedPtr<FActorEntityBridge> Stale = CreateTransformBridge(Actor, Retained.Get(), Owner);
			TSharedPtr<FActorEntityBridge> Survivor = CreateTransformBridge(ClientCharacter, Retained.Get(), SurvivorOwner);
			if (!Stale || !Survivor)
			{
				return;
			}
			ON_SCOPE_EXIT
			{
				if (Stale)
				{
					Stale->UnBind();
				}
				Survivor->UnBind();
			};
			ReadOverride = 1;
			if (!SetRule(Fixture.ClientContext.World))
			{
				return;
			}
			Stale->Bind();
			ReadOverride = 0;
			WriteOverride = 2;
			if (!SetRule(Fixture.ClientContext.World))
			{
				return;
			}
			Survivor->Bind();
			// Initial (2,2), post-GC (0,2), stale release (0,2), native (0,0), new bind (1,0).
			AddExpectedError(TEXT("can't read the transform of"), EAutomationExpectedErrorFlags::Contains, 2);
			AddExpectedError(TEXT("can't write the transform of"), EAutomationExpectedErrorFlags::Contains, 3);
			if (!CheckTransformAccess(Transform, 2, 2))
			{
				return;
			}
			TWeakObjectPtr<UActorEntityComponent> WeakOwner(Owner);
			Owner->SetIsReplicated(false);
			Actor->RemoveOwnedComponent(Owner);
			TestFalse(TEXT("collectable owner has no editor GC keep flags"), Owner->HasAnyFlags(GARBAGE_COLLECTION_KEEPFLAGS));
			Owner = nullptr;
			// Full-purge GC must not tear down the editor map or the live network worlds without their Deinitialize path.
			TArray<TStrongObjectPtr<UWorld>> ActiveWorlds;
			for (const FWorldContext& Context : GEngine->GetWorldContexts())
			{
				if (UWorld* World = Context.World())
				{
					ActiveWorlds.Emplace(World);
				}
			}
			CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS, true);
			if (!TestTrue(TEXT("owner weak lookup fails while its entity survived"), WeakOwner.Get() == nullptr && Retained.IsValid()))
			{
				return;
			}
			TestTrue(TEXT("other owner's actor callback survived GC"), ClientCharacter->GetRootComponent()->TransformUpdated.IsBoundToObject(Survivor.Get()));
			if (!CheckTransformAccess(Transform, 0, 2))
			{
				return;
			}
			Stale->UnBind();
			Stale->UnBind();
			Stale.Reset();
			if (!CheckTransformAccess(Transform, 0, 2))
			{
				return;
			}
			Survivor->UnBind();
			Survivor->UnBind();
			if (!CheckTransformAccess(Transform, 0, 0))
			{
				return;
			}
			ReadOverride = 1;
			WriteOverride = 0;
			if (!SetRule(Fixture.ClientContext.World))
			{
				return;
			}
			Survivor->Bind();
			CheckTransformAccess(Transform, 1, 0);
		});

		It("bridge bind destruction stops owner registration and replicated root adoption", [this]()
		{
			if (!SetUpWorlds())
			{
				return;
			}
			UE::Cadence::Tests::FScopedGWorld Scope(Fixture.ClientContext.World);
			Fixture.CVars.SetInt(TEXT("ActorEntity.Enabled"), 0);
			UActorEntitySubsystem* Subsystem = UActorEntitySubsystem::Get(Fixture.ClientContext.World);
			if (!TestNotNull(TEXT("client subsystem for registered reentrant bridges"), Subsystem))
			{
				return;
			}
			TStrongObjectPtr<USceneComponent> RegistrationOwner(NewObject<USceneComponent>());
			Subsystem->RegisterEntityBridgeForObject<TBindCallbackBridge<0>>(RegistrationOwner.Get(), ACharacter::StaticClass());
			Subsystem->RegisterEntityBridgeForObject<TBindCallbackBridge<1>>(RegistrationOwner.Get(), ACharacter::StaticClass());
			ON_SCOPE_EXIT
			{
				TBindCallbackBridge<0>::GetBindCallback() = nullptr;
				TBindCallbackBridge<1>::GetBindCallback() = nullptr;
				Subsystem->UnregisterEntityBridgesForOwner(RegistrationOwner.Get());
			};
			for (const bool bReplicatedRoot : {false, true})
			{
				ACharacter* LocalActor = bReplicatedRoot ? nullptr : Fixture.ClientContext.World->SpawnActor<ACharacter>(
					ACharacter::StaticClass(), FVector(4000.0, 0.0, 1000.0), FRotator::ZeroRotator);
				ACharacter* Actor = bReplicatedRoot ? ClientCharacter : LocalActor;
				if (!TestNotNull(TEXT("actor for owner destruction during bind"), Actor))
				{
					return;
				}
				ON_SCOPE_EXIT
				{
					if (LocalActor)
					{
						LocalActor->Destroy();
					}
				};
				TStrongObjectPtr<verse::entity> Target(CreateIsolatedClientEntity());
				TStrongObjectPtr<UActorEntityComponent> Owner(NewObject<UActorEntityComponent>(Actor));
				if (!TestTrue(TEXT("retained target and owner exist"), Target.Get() && Owner.Get()))
				{
					return;
				}
				Owner->SetRemoveEntityOnDestruction(false);
				int32 DestroyBinds = 0;
				int32 LaterBinds = 0;
				TBindCallbackBridge<0>::GetBindCallback() = [&Owner, &DestroyBinds](UActorEntityComponent& Component)
				{
					if (&Component == Owner.Get())
					{
						++DestroyBinds;
						Component.DestroyComponent();
					}
				};
				TBindCallbackBridge<1>::GetBindCallback() = [&Owner, &LaterBinds](UActorEntityComponent& Component)
				{
					if (&Component == Owner.Get())
					{
						++LaterBinds;
					}
				};
				ON_SCOPE_EXIT
				{
					TBindCallbackBridge<0>::GetBindCallback() = nullptr;
					TBindCallbackBridge<1>::GetBindCallback() = nullptr;
					if (IsValid(Owner.Get()))
					{
						Owner->DestroyComponent();
					}
				};
				if (!bReplicatedRoot)
				{
					Owner->SetRootEntity(Target.Get());
				}
				Owner->OnComponentCreated();
				if (bReplicatedRoot)
				{
					if (!TestTrue(TEXT("client owner deferred bridge binding until replication"), DestroyBinds == 0 && Owner->GetRootEntity() == nullptr))
					{
						return;
					}
					FStructProperty* MappingProperty = FindFProperty<FStructProperty>(Owner->GetClass(), TEXT("EntityMappingArray"));
					if (!TestTrue(TEXT("reflected replicated mapping matches the fixture type"), MappingProperty
						&& MappingProperty->Struct->GetFName() == TEXT("ActorEntityMappingArray")
						&& MappingProperty->Struct->GetStructureSize() == sizeof(FActorEntityMappingArray)) || !MappingProperty)
					{
						return;
					}
					// Exercise the real subscribed replication handler without exposing its private entry point.
					FActorEntityMappingArray& Mapping = *MappingProperty->ContainerPtrToValuePtr<FActorEntityMappingArray>(Owner.Get());
					Mapping.OnReplicatedAdd.Broadcast(Target.Get(), Actor);
				}
				TestEqual(TEXT("registered native bridge destroyed its owner during Bind"), DestroyBinds, 1);
				TestEqual(TEXT("owner destruction prevented subsequent bridge Bind"), LaterBinds, 0);
				TestFalse(TEXT("owner destroyed during Bind is invalid"), IsValid(Owner.Get()));
				TestNull(TEXT("destroyed owner did not retain or adopt the root after Bind"), Owner->GetRootEntity());
				TestFalse(TEXT("Bind continuation did not reinsert a destroyed owner mapping"), FActorEntitySubsystemTestAccess::ContainsMapping(*Subsystem, Target.Get()));
			}
		});

		It("bridge bind removal skips removed bridges and binds shifted survivors", [this]()
		{
			if (!SetUpWorlds())
			{
				return;
			}
			UE::Cadence::Tests::FScopedGWorld Scope(Fixture.ClientContext.World);
			Fixture.CVars.SetInt(TEXT("ActorEntity.Enabled"), 0);
			UActorEntitySubsystem* Subsystem = UActorEntitySubsystem::Get(Fixture.ClientContext.World);
			if (!TestNotNull(TEXT("client subsystem for removal during bind"), Subsystem))
			{
				return;
			}
			for (const bool bReplicatedSubentity : {false, true})
			{
				ACharacter* LocalActor = bReplicatedSubentity ? nullptr : Fixture.ClientContext.World->SpawnActor<ACharacter>(
					ACharacter::StaticClass(), FVector(4500.0, 0.0, 1000.0), FRotator::ZeroRotator);
				ACharacter* Actor = bReplicatedSubentity ? ClientCharacter : LocalActor;
				if (!TestNotNull(TEXT("actor for removal during bind"), Actor))
				{
					return;
				}
				ON_SCOPE_EXIT
				{
					if (LocalActor)
					{
						LocalActor->Destroy();
					}
				};
				TStrongObjectPtr<verse::entity> Target(CreateIsolatedClientEntity());
				TStrongObjectPtr<UActorEntityComponent> Owner(NewObject<UActorEntityComponent>(Actor));
				if (!TestTrue(TEXT("retained root and owner exist for bind removal"), Target.Get() && Owner.Get()))
				{
					return;
				}
				Owner->SetRemoveEntityOnDestruction(false);
				ON_SCOPE_EXIT
				{
					if (IsValid(Owner.Get()))
					{
						Owner->DestroyComponent();
					}
				};
				FActorEntityMappingArray* ReplicatedMapping = nullptr;
				TStrongObjectPtr<verse::entity> Subentity;
				TStrongObjectPtr<USceneComponent> SceneComponent;
				if (bReplicatedSubentity)
				{
					Owner->OnComponentCreated();
					if (!TestNull(TEXT("client owner awaits its replicated root"), Owner->GetRootEntity()))
					{
						return;
					}
					FStructProperty* MappingProperty = FindFProperty<FStructProperty>(Owner->GetClass(), TEXT("EntityMappingArray"));
					if (!TestTrue(TEXT("reflected mapping matches the bind-removal fixture type"), MappingProperty
						&& MappingProperty->Struct->GetFName() == TEXT("ActorEntityMappingArray")
						&& MappingProperty->Struct->GetStructureSize() == sizeof(FActorEntityMappingArray)) || !MappingProperty)
					{
						return;
					}
					ReplicatedMapping = MappingProperty->ContainerPtrToValuePtr<FActorEntityMappingArray>(Owner.Get());
					// Bind the ordinary root first, so the subentity appends after a live bridge and uses a registered owner.
					ReplicatedMapping->OnReplicatedAdd.Broadcast(Target.Get(), Actor);
					if (!TestTrue(TEXT("replicated root bound before the subentity"), Owner->GetRootEntity() == Target.Get()
						&& Target->GetComponentByType<verse::transform_component>()
						&& FActorEntitySubsystemTestAccess::ContainsMapping(*Subsystem, Target.Get())))
					{
						return;
					}
					Subentity.Reset(FEntityAutomationAccess::CreateEntity(Target.Get()));
					SceneComponent.Reset(NewObject<USceneComponent>(Actor));
					if (!TestTrue(TEXT("replicated subentity and scene component exist"), Subentity.Get() && SceneComponent.Get())
						|| !TestNotNull(TEXT("subentity has the component required by its bridge factories"), Subentity->CreateComponentNative<verse::transform_component>()))
					{
						return;
					}
				}
				else
				{
					Owner->SetRootEntity(Target.Get());
					// Initial Bind normally precedes registration; publish this retained root so public factory removal reaches it.
					Subsystem->RegisterActorEntity(Target.Get(), Owner.Get());
				}

				TStrongObjectPtr<USceneComponent> FirstRegistration(NewObject<USceneComponent>());
				TStrongObjectPtr<USceneComponent> RemovedRegistration(NewObject<USceneComponent>());
				TStrongObjectPtr<USceneComponent> SurvivorRegistration(NewObject<USceneComponent>());
				UClass* ObjectClass = bReplicatedSubentity ? USceneComponent::StaticClass() : ACharacter::StaticClass();
				Subsystem->RegisterEntityBridgeForObject<TBindCallbackBridge<2>>(FirstRegistration.Get(), ObjectClass);
				Subsystem->RegisterEntityBridgeForObject<TBindCallbackBridge<3>>(RemovedRegistration.Get(), ObjectClass);
				Subsystem->RegisterEntityBridgeForObject<TBindCallbackBridge<4>>(SurvivorRegistration.Get(), ObjectClass);
				ON_SCOPE_EXIT
				{
					TBindCallbackBridge<2>::GetBindCallback() = nullptr;
					TBindCallbackBridge<3>::GetBindCallback() = nullptr;
					TBindCallbackBridge<4>::GetBindCallback() = nullptr;
					Subsystem->UnregisterEntityBridgesForOwner(FirstRegistration.Get());
					Subsystem->UnregisterEntityBridgesForOwner(RemovedRegistration.Get());
					Subsystem->UnregisterEntityBridgesForOwner(SurvivorRegistration.Get());
				};
				int32 FirstBinds = 0;
				int32 RemovedBinds = 0;
				int32 SurvivorBinds = 0;
				TBindCallbackBridge<2>::GetBindCallback() = [Subsystem, &Owner, &RemovedRegistration, &FirstBinds](UActorEntityComponent& Component)
				{
					if (&Component == Owner.Get())
					{
						++FirstBinds;
						Subsystem->UnregisterEntityBridgesForOwner(RemovedRegistration.Get());
					}
				};
				TBindCallbackBridge<3>::GetBindCallback() = [&Owner, &RemovedBinds](UActorEntityComponent& Component)
				{
					if (&Component == Owner.Get())
					{
						++RemovedBinds;
					}
				};
				TBindCallbackBridge<4>::GetBindCallback() = [&Owner, &SurvivorBinds](UActorEntityComponent& Component)
				{
					if (&Component == Owner.Get())
					{
						++SurvivorBinds;
					}
				};
				if (bReplicatedSubentity)
				{
					ReplicatedMapping->OnReplicatedAdd.Broadcast(Subentity.Get(), SceneComponent.Get());
				}
				else
				{
					Owner->OnComponentCreated();
				}
				AddInfo(FString::Printf(TEXT("%s binding removal: first %d, removed %d, survivor %d"),
					bReplicatedSubentity ? TEXT("replicated subentity") : TEXT("initial root"), FirstBinds, RemovedBinds, SurvivorBinds));
				TestEqual(TEXT("first bridge bound exactly once before removing the later registration"), FirstBinds, 1);
				TestEqual(TEXT("removed later bridge was not bound"), RemovedBinds, 0);
				TestEqual(TEXT("surviving shifted bridge was still bound exactly once"), SurvivorBinds, 1);
				TestTrue(TEXT("owner survived bridge removal during Bind"), IsValid(Owner.Get()));
				TestTrue(TEXT("owner retained its root after bridge removal"), Owner->GetRootEntity() == Target.Get());
				TestTrue(TEXT("owner mapping remains valid after bridge removal"), FActorEntitySubsystemTestAccess::ContainsMapping(*Subsystem, Target.Get()));
			}
		});

		It("movement history requires the current root's actual transform bridge", [this]()
		{
			if (!SetUpWorlds())
			{
				return;
			}
			UE::Cadence::Tests::FScopedGWorld Scope(Fixture.ClientContext.World);
			UWorld* World = Fixture.ClientContext.World;
			UActorEntitySubsystem* Subsystem = UActorEntitySubsystem::Get(World);
			UActorEntityComponent* Owner = ClientCharacter->FindComponentByClass<UActorEntityComponent>();
			UCharacterMovementComponent* Movement = ClientCharacter->GetCharacterMovement();
			USceneComponent* Root = ClientCharacter->GetRootComponent();
			UCadenceStateCacheSubsystem* StateCache = UCadenceStateCacheSubsystem::GetActiveFor(World);
			APlayerController* Controller = Cast<APlayerController>(ClientCharacter->GetController());
			if (!TestTrue(TEXT("recording fixture has its current autonomous root and state cache"), Subsystem && Owner && Movement && Root && StateCache && Controller
				&& Owner->GetRootEntity() == ClientTransform->GetEntity() && Movement->UpdatedComponent == Root
				&& ClientCharacter->GetLocalRole() == ROLE_AutonomousProxy && Movement->MovementMode != MOVE_None && Movement->IsActive()
				&& !Root->GetAttachParent() && !Root->IsSimulatingPhysics() && World->OriginLocation == FIntVector::ZeroValue)
				|| !Subsystem || !Owner || !Movement || !Root || !StateCache || !Controller)
			{
				return;
			}
			FStructProperty* MappingProperty = FindFProperty<FStructProperty>(Owner->GetClass(), TEXT("EntityMappingArray"));
			if (!TestTrue(TEXT("reflected root mapping matches the recording fixture type"), MappingProperty
				&& MappingProperty->Struct->GetFName() == TEXT("ActorEntityMappingArray")
				&& MappingProperty->Struct->GetStructureSize() == sizeof(FActorEntityMappingArray)) || !MappingProperty)
			{
				return;
			}
			FActorEntityMappingArray& Mapping = *MappingProperty->ContainerPtrToValuePtr<FActorEntityMappingArray>(Owner);
			for (const TCHAR* Name : {TEXT("cadence.ExternalPoseCache"), TEXT("cadence.StateCache.TrackPredictedReads")})
			{
				IConsoleVariable* CVar = IConsoleManager::Get().FindConsoleVariable(Name);
				if (!TestNotNull(FString::Printf(TEXT("recording option %s exists"), Name), CVar))
				{
					return;
				}
				Fixture.CVars.SetInt(Name, 1);
				if (!TestEqual(FString::Printf(TEXT("recording option %s enabled"), Name), CVar->GetInt(), 1))
				{
					return;
				}
			}

			FNetworkPredictionData_Client_Character* ClientData = Movement->GetPredictionData_Client_Character();
			if (!TestNotNull(TEXT("client CMC prediction data"), ClientData))
			{
				return;
			}
			if (!TestFalse(TEXT("fixture has no correction awaiting a tick"), ClientData->bUpdatePosition))
			{
				return;
			}
			if (const FMovementBaseInterfaceData* Base = Movement->GetMovementBaseInterfaceData();
				!TestTrue(TEXT("fixture has no movement base"), !Base || !Base->IsSet()))
			{
				return;
			}
			FSavedMovePtr SavedAckedMove = ClientData->LastAckedMove;
			TArray<FSavedMovePtr> SavedMoves = MoveTemp(ClientData->SavedMoves);
			const float SavedAckRealTime = ClientData->LastReceivedAckRealTime;
			const bool bSavedJustTeleported = Movement->bJustTeleported;
			const float CorrectionTimeStamp = ClientData->CurrentTimeStamp;
			FSavedMovePtr CorrectionMove = MakeShared<FSavedMove_Character>();
			CorrectionMove->TimeStamp = CorrectionTimeStamp;
			CorrectionMove->bOldTimeStampBeforeReset = false;
			int32 CorrectionsObserved = 0;
			const FDelegateHandle CorrectionHandle = Movement->OnClientCorrectionApplied.AddLambda([&CorrectionsObserved]()
			{
				++CorrectionsObserved;
			});
			const FTransform OriginalRootPose = Root->GetComponentTransform();
			verse::entity* OriginalEntity = ClientTransform->GetEntity();
			ON_SCOPE_EXIT
			{
				Movement->OnClientCorrectionApplied.Remove(CorrectionHandle);
				Owner->SetRootEntity(OriginalEntity);
				ClientData->LastAckedMove = MoveTemp(SavedAckedMove);
				ClientData->SavedMoves = MoveTemp(SavedMoves);
				ClientData->LastReceivedAckRealTime = SavedAckRealTime;
				Root->SetWorldTransform(OriginalRootPose, false, nullptr, ETeleportType::TeleportPhysics);
				Movement->bJustTeleported = bSavedJustTeleported;
			};

			uint64 CaptureFrame = UCadenceSubsystem::GetCadenceFrameNumber(World) + 1;
			double CaptureSeconds = World->GetTimeSeconds();
			auto Capture = [this, StateCache, &CaptureFrame, &CaptureSeconds](verse::transform_component* Transform, const TCHAR* Label,
				bool bExpectedMovement, FCadenceSourceState* OutState = nullptr) -> bool
			{
				StateCache->TrackPredictedState(Transform, IReplicatedMovementHandler::EPredictedAccess::Read);
				StateCache->SyncTrackedObjects();
				StateCache->CaptureFrame(++CaptureFrame, CaptureSeconds += 1.0 / 60.0);
				FCadenceSourceState State;
				if (!TestTrue(FString::Printf(TEXT("%s has a fresh capture"), Label), StateCache->ReadCapturedState(Transform, CaptureFrame, State)))
				{
					return false;
				}
				TestEqual(FString::Printf(TEXT("%s records CMC opaque state only while eligible"), Label), !State.Opaque.IsEmpty(), bExpectedMovement);
				if (OutState)
				{
					*OutState = MoveTemp(State);
				}
				return true;
			};
			auto CheckUnchanged = [this, StateCache](verse::transform_component* Transform, uint64 Frame, const FCadenceSourceState& Before, const TCHAR* Label)
			{
				FCadenceSourceState After;
				if (TestTrue(FString::Printf(TEXT("%s history remains readable"), Label), StateCache->ReadCapturedState(Transform, Frame, After)))
				{
					TestTrue(FString::Printf(TEXT("%s summary ignores the CMC correction"), Label), After.Summary.X.Equals(Before.Summary.X)
						&& After.Summary.R.Equals(Before.Summary.R) && After.Summary.S.Equals(Before.Summary.S));
					TestTrue(FString::Printf(TEXT("%s opaque history ignores the CMC correction"), Label), After.Opaque == Before.Opaque);
				}
			};
			const FVector CorrectionDelta(125.0, 0.0, 0.0);
			auto Correct = [this, Movement, Root, Controller, ClientData, CorrectionMove, CorrectionTimeStamp, CorrectionDelta, &CorrectionsObserved]() -> bool
			{
				if (!TestFalse(TEXT("previous correction was consumed"), ClientData->bUpdatePosition))
				{
					return false;
				}
				ClientData->LastAckedMove.Reset();
				ClientData->SavedMoves.Reset();
				CorrectionMove->SavedLocation = Root->GetComponentLocation();
				CorrectionMove->SavedRotation = Root->GetComponentRotation();
				CorrectionMove->SavedVelocity = Movement->Velocity;
				CorrectionMove->StartPackedMovementMode = Movement->PackNetworkMovementMode();
				CorrectionMove->EndPackedMovementMode = CorrectionMove->StartPackedMovementMode;
				ClientData->SavedMoves.Add(CorrectionMove);
				const FVector CorrectedLocation = Root->GetComponentLocation() + CorrectionDelta;
				const FRotator CorrectedRotation = Root->GetComponentRotation();
				const int32 CorrectionsBefore = CorrectionsObserved;
				FMovementBaseInterfaceData NoBase;
				Movement->ClientAdjustPosition_Implementation(CorrectionTimeStamp, CorrectedLocation, Movement->Velocity, &NoBase, NAME_None,
					false, false, Movement->PackNetworkMovementMode(), TOptional<FRotator>(CorrectedRotation));
				const bool bAccepted = TestTrue(TEXT("receiver accepted the exact synthetic move and queued its correction"),
					ClientData->LastAckedMove == CorrectionMove && ClientData->SavedMoves.IsEmpty() && ClientData->bUpdatePosition);
				const bool bPoseApplied = TestTrue(TEXT("receiver applied the requested absolute pose"),
					Root->GetComponentLocation().Equals(CorrectedLocation, 0.01) && Root->GetComponentRotation().Equals(CorrectedRotation, 0.01));
				{
					// Let the tick publish the correction without predicting another move or advancing its key.
					APawn* SavedAcknowledgedPawn = Controller->AcknowledgedPawn;
					Controller->AcknowledgedPawn = nullptr;
					ON_SCOPE_EXIT
					{
						Controller->AcknowledgedPawn = SavedAcknowledgedPawn;
					};
					Movement->TickComponent(1.0f / 60.0f, LEVELTICK_All, &Movement->PrimaryComponentTick);
				}
				const bool bConsumed = TestFalse(TEXT("component tick consumed the correction"), ClientData->bUpdatePosition);
				const bool bSameTimeStamp = TestEqual(TEXT("component tick preserved the correction move key"), ClientData->CurrentTimeStamp, CorrectionTimeStamp);
				const bool bPublishedOnce = TestEqual(TEXT("component tick published exactly one correction"), CorrectionsObserved, CorrectionsBefore + 1);
				const bool bNoNewMove = TestTrue(TEXT("component tick did not create another saved move"),
					ClientData->LastAckedMove == CorrectionMove && ClientData->SavedMoves.IsEmpty());
				return bAccepted && bPoseApplied && bConsumed && bSameTimeStamp && bPublishedOnce && bNoNewMove;
			};

			struct FRecordedMovementSlot
			{
				double MoveKey = 0.0;
				bool bDiscontinuous = false;
				FTransform Predicted;
				TArray<FTransform> PhasePoses;
			};
			// Decode the versioned payload so changing any opaque byte cannot stand in for correcting its poses.
			auto ReadMovementSlot = [this](const FCadenceSourceState& State, FRecordedMovementSlot& OutSlot, bool bRequirePhasePoses = true) -> bool
			{
				if (!TestFalse(TEXT("correction fixture captured opaque movement state"), State.Opaque.IsEmpty()))
				{
					return false;
				}
				FMemoryReaderView Reader(State.Opaque);
				uint8 Version = 0;
				uint8 Flags = 0;
				Reader << Version << Flags;
				if (!TestTrue(TEXT("correction fixture has a version-one slot with a move key"), Version == 1 && (Flags & 1) != 0))
				{
					return false;
				}
				OutSlot.bDiscontinuous = (Flags & 2) != 0;
				Reader << OutSlot.MoveKey;
				FVector Location;
				FQuat Rotation;
				Reader << Location << Rotation;
				OutSlot.Predicted = FTransform(Rotation, Location);
				auto ReadDependent = [&Reader]()
				{
					uint8 bHasDependent = 0;
					Reader << bHasDependent;
					if (bHasDependent)
					{
						FVector DependentLocation;
						FQuat DependentRotation;
						FVector DependentScale;
						Reader << DependentLocation << DependentRotation << DependentScale;
					}
				};
				ReadDependent();
				uint8 NumPhasePoses = 0;
				Reader << NumPhasePoses;
				OutSlot.PhasePoses.Reset();
				for (int32 Index = 0; Index < NumPhasePoses && !Reader.IsError(); ++Index)
				{
					uint8 Phase = 0;
					Reader << Phase << Location << Rotation;
					ReadDependent();
					uint8 bHasMoveKey = 0;
					Reader << bHasMoveKey;
					double MoveKey = 0.0;
					if (bHasMoveKey)
					{
						Reader << MoveKey;
					}
					if (!TestTrue(TEXT("recorded phase has the correction's matching move key"), bHasMoveKey != 0 && MoveKey == OutSlot.MoveKey))
					{
						return false;
					}
					OutSlot.PhasePoses.Emplace(Rotation, Location);
				}
				return TestTrue(bRequirePhasePoses ? TEXT("movement payload decoded completely with at least one phase pose") : TEXT("movement payload decoded completely"),
					!Reader.IsError() && Reader.AtEnd() && (!bRequirePhasePoses || !OutSlot.PhasePoses.IsEmpty()));
			};
			auto CheckShifted = [this, StateCache, &ReadMovementSlot](verse::transform_component* Transform, uint64 Frame, const FCadenceSourceState& Before,
				const FVector& Shift, const TCHAR* Label)
			{
				FCadenceSourceState After;
				if (!TestTrue(FString::Printf(TEXT("%s history remains readable"), Label), StateCache->ReadCapturedState(Transform, Frame, After)))
				{
					return;
				}
				TestTrue(FString::Printf(TEXT("%s summary receives every CMC correction"), Label), After.Summary.X.Equals(Before.Summary.X + Shift, 0.01)
					&& After.Summary.R.Equals(Before.Summary.R) && After.Summary.S.Equals(Before.Summary.S));
				FRecordedMovementSlot BeforeSlot;
				FRecordedMovementSlot AfterSlot;
				if (!ReadMovementSlot(Before, BeforeSlot, false) || !ReadMovementSlot(After, AfterSlot, false))
				{
					return;
				}
				TestEqual(FString::Printf(TEXT("%s retains its CMC move key"), Label), AfterSlot.MoveKey, BeforeSlot.MoveKey);
				TestTrue(FString::Printf(TEXT("%s opaque endpoint receives every CMC correction"), Label),
					AfterSlot.Predicted.GetLocation().Equals(BeforeSlot.Predicted.GetLocation() + Shift, 0.01)
					&& AfterSlot.Predicted.GetRotation().Equals(BeforeSlot.Predicted.GetRotation()));
				if (!TestEqual(FString::Printf(TEXT("%s retains every phase pose"), Label), AfterSlot.PhasePoses.Num(), BeforeSlot.PhasePoses.Num()))
				{
					return;
				}
				for (int32 Index = 0; Index < BeforeSlot.PhasePoses.Num(); ++Index)
				{
					TestTrue(FString::Printf(TEXT("%s phase pose receives every CMC correction"), Label),
						AfterSlot.PhasePoses[Index].GetLocation().Equals(BeforeSlot.PhasePoses[Index].GetLocation() + Shift, 0.01)
						&& AfterSlot.PhasePoses[Index].GetRotation().Equals(BeforeSlot.PhasePoses[Index].GetRotation()));
				}
			};

			{
				IConsoleVariable* PoseCache = IConsoleManager::Get().FindConsoleVariable(TEXT("cadence.ExternalPoseCache"));
				UCadenceSubsystem* Cadence = World->GetSubsystem<UCadenceSubsystem>();
				if (!TestTrue(TEXT("paused-capture regression starts in an enabled forward frame"), PoseCache && PoseCache->GetInt() == 1
					&& Cadence && !Cadence->IsAlignmentStepActive() && !UCadenceSubsystem::IsResimulatingFrame(World)) || !PoseCache || !Cadence)
				{
					return;
				}
				for (const TCHAR* Name : {TEXT("SceneGraph.Predicts.TransformRead"), TEXT("SceneGraph.Predicts.TransformWrite"),
					TEXT("SceneGraph.Predicts.TransformBridgeRead"), TEXT("SceneGraph.Predicts.TransformBridgeWrite")})
				{
					IConsoleVariable* CVar = IConsoleManager::Get().FindConsoleVariable(Name);
					if (!TestNotNull(FString::Printf(TEXT("paused-capture policy %s exists"), Name), CVar))
					{
						return;
					}
					Fixture.CVars.SetInt(Name, 4);
					if (!TestEqual(FString::Printf(TEXT("paused-capture policy %s is deny"), Name), CVar->GetInt(), 4))
					{
						return;
					}
				}
				FCadenceSourceState BeforePause;
				FRecordedMovementSlot BeforePauseSlot;
				const TSharedRef<bool> bSampledPhase = MakeShared<bool>(false);
				const TSharedRef<uint64> PhaseFrame = MakeShared<uint64>(0);
				StateCache->TrackPredictedState(ClientTransform, IReplicatedMovementHandler::EPredictedAccess::Read);
				StateCache->SyncTrackedObjects();
				{
					// Let real phase dispatch sample the bound source without predicting another CMC move.
					APawn* SavedAcknowledgedPawn = Controller->AcknowledgedPawn;
					Controller->AcknowledgedPawn = nullptr;
					ON_SCOPE_EXIT
					{
						Controller->AcknowledgedPawn = SavedAcknowledgedPawn;
						ClientProbe->OnRunEnd = nullptr;
					};
					ClientProbe->OnRunEnd = [bSampledPhase, PhaseFrame](uint64 Frame, bool bResimulating)
					{
						if (!*bSampledPhase && !bResimulating)
						{
							*bSampledPhase = true;
							*PhaseFrame = Frame;
						}
					};
					Fixture.TickUntil([bSampledPhase]()
					{
						return *bSampledPhase;
					}, 120);
				}
				if (!TestTrue(TEXT("real forward phase produced captured movement poses"), *bSampledPhase)
					|| !TestTrue(TEXT("forward frame captured the bound source's phase history"), StateCache->ReadCapturedState(ClientTransform, *PhaseFrame + 1, BeforePause))
					|| !ReadMovementSlot(BeforePause, BeforePauseSlot)
					|| !TestEqual(TEXT("phase sampling preserved the correction timestamp"), ClientData->CurrentTimeStamp, CorrectionTimeStamp)
					|| !TestTrue(TEXT("phase sampling preserved the recorded CMC endpoint"), BeforePauseSlot.Predicted.GetLocation().Equals(Root->GetComponentLocation(), 0.01)
						&& BeforePauseSlot.Predicted.GetRotation().Equals(Root->GetComponentQuat(), 0.01))
					|| !TestEqual(TEXT("retained slot matches the synthetic correction timestamp"), BeforePauseSlot.MoveKey, static_cast<double>(CorrectionTimeStamp)))
				{
					return;
				}
				const uint64 RetainedFrame = *PhaseFrame + 1;
				CaptureFrame = FMath::Max(CaptureFrame, RetainedFrame);
				CaptureSeconds = World->GetTimeSeconds();
				const FVector LocalBeforePause = ClientTransform->GetLocalFTransformDirect().GetLocation();
				ON_SCOPE_EXIT
				{
					Fixture.CVars.SetInt(TEXT("cadence.ExternalPoseCache"), 1);
				};
				Fixture.CVars.SetInt(TEXT("cadence.ExternalPoseCache"), 0);
				if (!TestEqual(TEXT("movement capture is effectively disabled"), PoseCache->GetInt(), 0)
					|| !TestTrue(TEXT("pausing capture preserves the physical CMC root binding"), Subsystem->IsTransformBridgedTo(*ClientTransform, *Root)
						&& Movement->UpdatedComponent == Root && ClientCharacter->GetRootComponent() == Root)
					|| !Correct())
				{
					return;
				}
				FCadenceSourceState WhilePaused;
				FRecordedMovementSlot WhilePausedSlot;
				if (!TestEqual(TEXT("capture remains disabled after receiver and tick delivery"), PoseCache->GetInt(), 0)
					|| !TestTrue(TEXT("retained history is readable while capture is disabled"), StateCache->ReadCapturedState(ClientTransform, RetainedFrame, WhilePaused))
					|| !ReadMovementSlot(WhilePaused, WhilePausedSlot))
				{
					return;
				}
				const FVector PausedLocalShift = ClientTransform->GetLocalFTransformDirect().GetLocation() - LocalBeforePause;
				TestTrue(TEXT("retained summary receives a nonzero correction while capture is disabled"), !PausedLocalShift.IsNearlyZero()
					&& WhilePaused.Summary.X.Equals(BeforePause.Summary.X + PausedLocalShift, 0.01)
					&& WhilePaused.Summary.R.Equals(BeforePause.Summary.R) && WhilePaused.Summary.S.Equals(BeforePause.Summary.S));
				TestTrue(TEXT("retained opaque predicted endpoint shifts while capture is disabled"),
					WhilePausedSlot.Predicted.GetLocation().Equals(BeforePauseSlot.Predicted.GetLocation() + CorrectionDelta, 0.01)
					&& WhilePausedSlot.Predicted.GetRotation().Equals(BeforePauseSlot.Predicted.GetRotation()));
				if (!TestEqual(TEXT("correction retains every recorded phase pose"), WhilePausedSlot.PhasePoses.Num(), BeforePauseSlot.PhasePoses.Num()))
				{
					return;
				}
				for (int32 Index = 0; Index < BeforePauseSlot.PhasePoses.Num(); ++Index)
				{
					TestTrue(TEXT("retained opaque phase pose shifts while capture is disabled"),
						WhilePausedSlot.PhasePoses[Index].GetLocation().Equals(BeforePauseSlot.PhasePoses[Index].GetLocation() + PausedLocalShift, 0.01)
						&& WhilePausedSlot.PhasePoses[Index].GetRotation().Equals(BeforePauseSlot.PhasePoses[Index].GetRotation()));
				}
				Fixture.CVars.SetInt(TEXT("cadence.ExternalPoseCache"), 1);
				FCadenceSourceState AfterResume;
				FCadenceSourceState FreshState;
				if (!TestEqual(TEXT("movement capture is effectively reenabled"), PoseCache->GetInt(), 1)
					|| !Capture(ClientTransform, TEXT("bound root records again after resume"), true, &FreshState)
					|| !TestTrue(TEXT("corrected retained history is readable after resume"), StateCache->ReadCapturedState(ClientTransform, RetainedFrame, AfterResume)))
				{
					return;
				}
				TestTrue(TEXT("resuming capture preserves corrected summary and phase history"), AfterResume.Summary.X.Equals(WhilePaused.Summary.X)
					&& AfterResume.Summary.R.Equals(WhilePaused.Summary.R) && AfterResume.Summary.S.Equals(WhilePaused.Summary.S)
					&& AfterResume.Opaque == WhilePaused.Opaque && !FreshState.Opaque.IsEmpty());
			}
			for (const int32 Policy : {0, 4})
			{
				for (const TCHAR* Name : {TEXT("SceneGraph.Predicts.TransformRead"), TEXT("SceneGraph.Predicts.TransformWrite"),
					TEXT("SceneGraph.Predicts.TransformBridgeRead"), TEXT("SceneGraph.Predicts.TransformBridgeWrite")})
				{
					IConsoleVariable* CVar = IConsoleManager::Get().FindConsoleVariable(Name);
					if (!TestNotNull(FString::Printf(TEXT("recording policy %s exists"), Name), CVar))
					{
						return;
					}
					Fixture.CVars.SetInt(Name, Policy);
					if (!TestEqual(FString::Printf(TEXT("recording policy %s applied"), Name), CVar->GetInt(), Policy))
					{
						return;
					}
				}
				AddInfo(FString::Printf(TEXT("movement binding with native and bridge policies %d"), Policy));
				TestTrue(TEXT("ordinary root has a real transform bridge"), Subsystem->IsTransformBridgedTo(*ClientTransform, *Root));
				if (!Capture(ClientTransform, TEXT("bound control"), true) || !SetRule(World, true))
				{
					return;
				}
				TStrongObjectPtr<verse::entity> NativeEntity(CreateIsolatedClientEntity());
				if (!TestNotNull(TEXT("replacement root entity"), NativeEntity.Get()))
				{
					return;
				}
				Mapping.OnReplicatedAdd.Broadcast(NativeEntity.Get(), ClientCharacter);
				if (!TestTrue(TEXT("partial interop maps the pawn without creating a transform"), Owner->GetRootEntity() == NativeEntity.Get()
					&& Subsystem->FindEntityForActor(ClientCharacter, false) == NativeEntity.Get() && Subsystem->FindActorForEntity(NativeEntity.Get()) == ClientCharacter
					&& !NativeEntity->GetComponentByType<verse::transform_component>()))
				{
					return;
				}
				verse::transform_component* NativeTransform = NativeEntity->CreateComponentNative<verse::transform_component>();
				if (!TestNotNull(TEXT("native transform added after partial interop mapping"), NativeTransform)
					|| !TestTrue(TEXT("retained-history fixture has an identity dependent transform"), NativeTransform->GetDependentTransform().Equals(FTransform::Identity)))
				{
					return;
				}
				TestFalse(TEXT("root mapping does not manufacture a physical binding"), Subsystem->IsTransformBridgedTo(*NativeTransform, *Root));
				FCadenceSourceState NativeState;
				if (!Capture(NativeTransform, TEXT("mapped native root"), false, &NativeState))
				{
					return;
				}
				const uint64 NativeFrame = CaptureFrame;
				if (!Capture(ClientTransform, TEXT("bound former root"), true))
				{
					return;
				}
				TestTrue(TEXT("former root remains physically bound despite entity mapping replacement"), Subsystem->IsTransformBridgedTo(*ClientTransform, *Root));
				TestTrue(TEXT("former root reverse lookup remains available"), Subsystem->FindActorForEntity(OriginalEntity) == ClientCharacter);

				TSharedPtr<FActorEntityBridge> Bridge = CreateTransformBridge(ClientCharacter, NativeEntity.Get(), Owner);
				if (!Bridge.IsValid())
				{
					return;
				}
				ON_SCOPE_EXIT
				{
					Bridge->UnBind();
					Owner->SetRootEntity(OriginalEntity);
				};
				Bridge->Bind();
				TestTrue(TEXT("factory-created bridge contributes its actual scene binding"), Subsystem->IsTransformBridgedTo(*NativeTransform, *Root));
				TStrongObjectPtr<USceneComponent> OtherScene(NewObject<USceneComponent>(ClientCharacter));
				TestFalse(TEXT("binding query rejects a different scene component on the same pawn"), Subsystem->IsTransformBridgedTo(*NativeTransform, *OtherScene.Get()));
				FCadenceSourceState BoundState;
				if (!Capture(NativeTransform, TEXT("factory-bound current root"), true, &BoundState))
				{
					return;
				}
				const uint64 BoundFrame = CaptureFrame;
				const FVector BeforeCorrection = NativeTransform->GetLocalFTransformDirect().GetLocation();
				if (!Correct())
				{
					return;
				}
				FCadenceSourceState CorrectedState;
				if (!TestTrue(TEXT("bound correction history remains readable"), StateCache->ReadCapturedState(NativeTransform, BoundFrame, CorrectedState)))
				{
					return;
				}
				const FVector LocalShift = NativeTransform->GetLocalFTransformDirect().GetLocation() - BeforeCorrection;
				TestTrue(TEXT("bound control actually receives a nonzero correction shift"), !LocalShift.IsNearlyZero()
					&& CorrectedState.Summary.X.Equals(BoundState.Summary.X + LocalShift, 0.01));
				TestTrue(TEXT("bound correction revises its opaque movement slot"), CorrectedState.Opaque != BoundState.Opaque);
				CheckUnchanged(NativeTransform, NativeFrame, NativeState, TEXT("pre-binding native capture after bound correction"));

				Bridge->UnBind();
				TestFalse(TEXT("factory unbind removes actual binding"), Subsystem->IsTransformBridgedTo(*NativeTransform, *Root));
				TestTrue(TEXT("unbind preserves both directions of the root mapping"), Subsystem->FindEntityForActor(ClientCharacter, false) == NativeEntity.Get()
					&& Subsystem->FindActorForEntity(NativeEntity.Get()) == ClientCharacter);
				FCadenceSourceState UnboundState;
				if (!Capture(NativeTransform, TEXT("unbound mapped root"), false, &UnboundState))
				{
					return;
				}
				const uint64 UnboundFrame = CaptureFrame;
				if (!Correct())
				{
					return;
				}
				CheckShifted(NativeTransform, BoundFrame, BoundState, 2.0 * CorrectionDelta, TEXT("retained bound frame during unbind gap"));
				CheckUnchanged(NativeTransform, NativeFrame, NativeState, TEXT("pre-binding native capture after gap correction"));
				CheckUnchanged(NativeTransform, UnboundFrame, UnboundState, TEXT("unbound native capture after gap correction"));

				const FVector TeleportedLocation = Root->GetComponentLocation() + FVector(100000.0, 0.0, 0.0);
				const int32 CorrectionsBeforeTeleport = CorrectionsObserved;
				Root->SetWorldLocation(TeleportedLocation, false, nullptr, ETeleportType::TeleportPhysics);
				if (!TestTrue(TEXT("unbound root teleports without a CMC correction"), Root->GetComponentLocation().Equals(TeleportedLocation, 0.01)
					&& CorrectionsObserved == CorrectionsBeforeTeleport))
				{
					return;
				}
				Bridge->Bind();
				FCadenceSourceState ReboundState;
				if (!Capture(NativeTransform, TEXT("rebound current root"), true, &ReboundState))
				{
					return;
				}
				const uint64 ReboundFrame = CaptureFrame;
				FRecordedMovementSlot ReboundSlot;
				FCadenceSourceState ContinuousState;
				FRecordedMovementSlot ContinuousSlot;
				if (!ReadMovementSlot(ReboundState, ReboundSlot, false)
					|| !Capture(NativeTransform, TEXT("unchanged rebound current root"), true, &ContinuousState)
					|| !ReadMovementSlot(ContinuousState, ContinuousSlot, false))
				{
					return;
				}
				TestTrue(TEXT("first rebound movement sample is discontinuous after the binding gap"), ReboundSlot.bDiscontinuous);
				TestFalse(TEXT("next unchanged movement sample is continuous"), ContinuousSlot.bDiscontinuous);
				Owner->SetRootEntity(OriginalEntity);
				TestTrue(TEXT("former factory root stays physically bound after entity mapping replacement"), Owner->GetRootEntity() == OriginalEntity
					&& Subsystem->FindEntityForActor(ClientCharacter, false) == OriginalEntity && NativeTransform->GetEntity() != OriginalEntity
					&& Subsystem->IsTransformBridgedTo(*NativeTransform, *Root));
				if (!Capture(NativeTransform, TEXT("bound former factory root"), true) || !Correct())
				{
					return;
				}
				if (!TestTrue(TEXT("bound former factory root corrected history remains readable"), StateCache->ReadCapturedState(NativeTransform, ReboundFrame, CorrectedState)))
				{
					return;
				}
				TestTrue(TEXT("mapping-only change preserves correction of bound movement history"), !CorrectedState.Summary.X.Equals(ReboundState.Summary.X)
					&& CorrectedState.Opaque != ReboundState.Opaque);
				CheckShifted(NativeTransform, BoundFrame, BoundState, 3.0 * CorrectionDelta, TEXT("retained bound frame after rebind"));
				CheckUnchanged(NativeTransform, NativeFrame, NativeState, TEXT("pre-binding native capture after rebind correction"));
				CheckUnchanged(NativeTransform, UnboundFrame, UnboundState, TEXT("unbound native capture after rebind correction"));
				{
					ON_SCOPE_EXIT
					{
						ClientCharacter->SetRootComponent(Root);
					};
					if (!TestTrue(TEXT("owned alternate scene root leaves CMC on the original root"), ClientCharacter->SetRootComponent(OtherScene.Get())
						&& ClientCharacter->GetRootComponent() == OtherScene.Get() && Movement->UpdatedComponent == Root
						&& ClientCharacter->GetRootComponent() != Movement->UpdatedComponent
						&& Subsystem->IsTransformBridgedTo(*NativeTransform, *Root)))
					{
						return;
					}
					FCadenceSourceState AlternateRootState;
					if (!Capture(NativeTransform, TEXT("scene root differs from CMC updated component"), false, &AlternateRootState))
					{
						return;
					}
					const uint64 AlternateRootFrame = CaptureFrame;
					if (!Correct())
					{
						return;
					}
					CheckShifted(NativeTransform, ReboundFrame, CorrectedState, CorrectionDelta, TEXT("retained bound frame with alternate scene root"));
					CheckUnchanged(NativeTransform, AlternateRootFrame, AlternateRootState, TEXT("native alternate-root capture after correction"));
				}
				if (!TestTrue(TEXT("original scene root restored with unchanged CMC ownership"), ClientCharacter->GetRootComponent() == Root
					&& Movement->UpdatedComponent == Root)
					|| !Capture(NativeTransform, TEXT("restored scene root"), true) || !Capture(ClientTransform, TEXT("restored bound control"), true))
				{
					return;
				}
			}
		});

		It("ordinary bridge mirrors preserve tracking enrollment and captures", [this]()
		{
			if (!SetUpWorlds())
			{
				return;
			}
			UWorld* World = Fixture.ClientContext.World;
			UE::Cadence::Tests::FScopedGWorld Scope(World);
			IConsoleVariable* TrackPredictedReads = IConsoleManager::Get().FindConsoleVariable(TEXT("cadence.StateCache.TrackPredictedReads"));
			if (!TestNotNull(TEXT("predicted read tracking option exists"), TrackPredictedReads))
			{
				return;
			}
			Fixture.CVars.SetInt(TEXT("cadence.StateCache.TrackPredictedReads"), 1);
			if (!TestEqual(TEXT("predicted read tracking is enabled"), TrackPredictedReads->GetInt(), 1))
			{
				return;
			}
			IConsoleVariable* AllowEntityToActorOnClient = IConsoleManager::Get().FindConsoleVariable(TEXT("ActorEntity.TransformBridge.AllowEntityToActorOnClient"));
			if (!TestNotNull(TEXT("client entity-to-actor bridge option exists"), AllowEntityToActorOnClient))
			{
				return;
			}
			Fixture.CVars.SetInt(TEXT("ActorEntity.TransformBridge.AllowEntityToActorOnClient"), 0);
			if (!TestEqual(TEXT("client entity-to-actor bridge is disabled"), AllowEntityToActorOnClient->GetInt(), 0))
			{
				return;
			}
			UCadenceStateCacheSubsystem* StateCache = UCadenceStateCacheSubsystem::GetActiveFor(World);
			IReplicatedMovementHandler* Previous = World->GetReplicatedMovementHandler();
			if (!TestNotNull(TEXT("client state cache for ordinary mirror"), StateCache)
				|| !TestNotNull(TEXT("client prediction handler for ordinary mirror"), Previous))
			{
				return;
			}
			TStrongObjectPtr<AActor> Actor(World->SpawnActor<AActor>());
			TStrongObjectPtr<verse::entity> Target(CreateIsolatedClientEntity());
			if (!TestTrue(TEXT("ordinary actor and isolated entity exist"), Actor.IsValid() && Target.IsValid()))
			{
				return;
			}
			ON_SCOPE_EXIT
			{
				Actor->Destroy(true);
				FEntityAutomationAccess::Shutdown(Target.Get(), World);
			};
			Actor->SetRole(ROLE_SimulatedProxy);
			if (!TestTrue(TEXT("ordinary actor is a simulated client proxy"), Actor->GetLocalRole() == ROLE_SimulatedProxy)
				|| !TestFalse(TEXT("ordinary client proxy has no authority"), Actor->HasAuthority()))
			{
				return;
			}
			TStrongObjectPtr<USceneComponent> Scene(NewObject<USceneComponent>(Actor.Get()));
			TStrongObjectPtr<UActorEntityComponent> Owner(NewObject<UActorEntityComponent>(Actor.Get()));
			Actor->SetRootComponent(Scene.Get());
			Actor->AddInstanceComponent(Scene.Get());
			Scene->RegisterComponent();
			Scene->SetWorldLocation(FVector(5300.0, 100.0, 1100.0));
			Owner->SetRootEntity(Target.Get());
			Owner->SetRemoveEntityOnDestruction(false);
			verse::transform_component* Transform = Target->CreateComponentNative<verse::transform_component>();
			TSharedPtr<FActorEntityBridge> Bridge = CreateTransformBridge(Actor.Get(), Target.Get(), Owner.Get());
			if (!TestTrue(TEXT("ordinary bridge fixture exists without a pawn"), Transform && Bridge && !Cast<APawn>(Actor.Get())) || !Transform || !Bridge.IsValid())
			{
				return;
			}
			ON_SCOPE_EXIT
			{
				Bridge->UnBind();
			};
			Bridge->Bind();
			if (!TestTrue(TEXT("ordinary transform is physically bridged"), UActorEntitySubsystem::Get(World)->IsTransformBridgedTo(*Transform, *Scene.Get())))
			{
				return;
			}
			StateCache->SyncTrackedObjects();
			TestFalse(TEXT("untouched ordinary bridge starts untracked"), StateCache->IsTracked(Transform));
			FTrackingMovementHandler Handler(*Previous, Transform);
			World->ClearReplicatedMovementHandler(Previous);
			World->SetReplicatedMovementHandler(&Handler);
			ON_SCOPE_EXIT
			{
				World->ClearReplicatedMovementHandler(&Handler);
				World->SetReplicatedMovementHandler(Previous);
			};
			const FVector Delta(125.0, 0.0, 0.0);
			if (!RunInClientPredicts([&, this]()
			{
				const FTransform Before = Transform->GetGlobalFTransformDirect();
				Scene->SetWorldLocation(Scene->GetComponentLocation() + Delta, false, nullptr, ETeleportType::TeleportPhysics);
				TestTrue(TEXT("untouched ordinary bridge mirrors during predicts"), Transform->GetGlobalFTransformDirect().GetLocation().Equals(Before.GetLocation() + Delta, 0.01));
			}))
			{
				return;
			}
			StateCache->SyncTrackedObjects();
			TestEqual(TEXT("untouched ordinary mirror sends no prediction write"), Handler.Writes, 0);
			TestEqual(TEXT("untouched ordinary mirror sends no prediction read"), Handler.Reads, 0);
			TestFalse(TEXT("predicts movement alone leaves ordinary bridge untracked"), StateCache->IsTracked(Transform));
			if (!TestTrue(TEXT("valid read registration admits ordinary source"), StateCache->TrackPredictedState(Transform, IReplicatedMovementHandler::EPredictedAccess::Read)))
			{
				return;
			}
			StateCache->SyncTrackedObjects();
			if (!TestTrue(TEXT("ordinary source is tracked after read registration"), StateCache->IsTracked(Transform)))
			{
				return;
			}
			Handler.Writes = 0;
			Handler.Reads = 0;
			if (!RunInClientPredicts([&, this]()
			{
				const FTransform Before = Transform->GetGlobalFTransformDirect();
				Scene->SetWorldLocation(Scene->GetComponentLocation() + Delta, false, nullptr, ETeleportType::TeleportPhysics);
				const FTransform Mirrored = Transform->GetGlobalFTransformDirect();
				TestTrue(TEXT("tracked ordinary bridge mirrors during predicts"), Mirrored.GetLocation().Equals(Before.GetLocation() + Delta, 0.01));
			}))
			{
				return;
			}
			const uint64 Frame = UCadenceSubsystem::GetCadenceFrameNumber(World) + 1;
			StateCache->CaptureFrame(Frame, World->GetTimeSeconds());
			FCadenceSourceState Captured;
			if (TestTrue(TEXT("registered ordinary source continues capturing"), StateCache->ReadCapturedState(Transform, Frame, Captured)))
			{
				TestTrue(TEXT("ordinary capture reflects mirrored pose"), Captured.Summary.X.Equals(Transform->GetLocalFTransform().GetLocation(), 0.01));
			}
			TestEqual(TEXT("tracked ordinary mirror sends no prediction write"), Handler.Writes, 0);
			TestEqual(TEXT("tracked ordinary mirror sends no prediction read"), Handler.Reads, 0);
		});

		It("a frame resimulated in parts poses the movement-driven root at the server's instant in the part that ends there", [this]()
		{
			if (!SetUpWorlds() || CadenceMode != UE::Cadence::Tests::ECadenceMode::VariableTick)
			{
				return;
			}
			UE::Cadence::Tests::FScopedGWorld Scope(Fixture.ClientContext.World);
			UWorld* World = Fixture.ClientContext.World;
			USceneComponent* Root = ClientCharacter->GetRootComponent();
			UCadenceStateCacheSubsystem* StateCache = UCadenceStateCacheSubsystem::GetActiveFor(World);
			UCadenceSubsystem* Cadence = World->GetSubsystem<UCadenceSubsystem>();
			APlayerController* Controller = Cast<APlayerController>(ClientCharacter->GetController());
			if (!TestTrue(TEXT("fixture has its autonomous root, state cache and driver"), Root && StateCache && Cadence && Controller) || !Root || !StateCache || !Cadence || !Controller)
			{
				return;
			}
			Fixture.CVars.SetInt(TEXT("cadence.ExternalPoseCache"), 1);

			/** A client-only actor whose server state lands inside a frame: the resim runs that frame in two parts. */
			AActor* Unit = World->SpawnActor<AActor>();
			USceneComponent* UnitRoot = Unit ? NewObject<USceneComponent>(Unit, TEXT("Root")) : nullptr;
			if (!TestNotNull(TEXT("client-only actor"), UnitRoot) || !Unit || !UnitRoot)
			{
				return;
			}
			Unit->SetRootComponent(UnitRoot);
			UnitRoot->RegisterComponent();
			if (!TestTrue(TEXT("client-only actor is tracked"), StateCache->RegisterActorSource(Unit) != INDEX_NONE))
			{
				return;
			}
			StateCache->TrackPredictedState(ClientTransform, IReplicatedMovementHandler::EPredictedAccess::Read);
			StateCache->SyncTrackedObjects();

			/** What the probe's handler finds on the root's transform as it starts, forward by frame and in resimulated runs in order. */
			ProbeForwardPoses.Reset();
			ProbeResimPoses.Reset();
			const FTransform OriginalRootPose = Root->GetComponentTransform();
			APawn* SavedAcknowledgedPawn = Controller->AcknowledgedPawn;
			/** No move of the movement component's own: the root is moved below, and nothing is sent for the server to correct. */
			Controller->AcknowledgedPawn = nullptr;
			ON_SCOPE_EXIT
			{
				ClientProbe->OnRunBegin = nullptr;
				Controller->AcknowledgedPawn = SavedAcknowledgedPawn;
				Root->SetWorldTransform(OriginalRootPose, false, nullptr, ETeleportType::TeleportPhysics);
			};
			ClientProbe->OnRunBegin = [this](uint64 Frame, bool bResimulating)
			{
				const FVector Location = ClientTransform->GetLocalFTransformDirect().GetLocation();
				if (bResimulating)
				{
					ProbeResimPoses.Emplace(Frame, Location);
				}
				else
				{
					ProbeForwardPoses.Add(Frame, Location);
				}
			};
			auto MoveAndTick = [this, Root]()
			{
				Root->SetWorldLocation(Root->GetComponentLocation() + FVector(3.0, 0.0, 0.0), false, nullptr, ETeleportType::TeleportPhysics);
				Fixture.Tick();
			};
			for (int32 Index = 0; Index < 12; ++Index)
			{
				MoveAndTick();
			}

			/** The actor's state halfway into the frame that ended four captures back, 50 cm from where the actor stands. */
			const double StepSeconds = UCadenceSubsystem::GetPhysicsStepSeconds(World);
			const uint64 Slot = UCadenceSubsystem::GetCadenceFrameNumber(World) + 1 - 4;
			const FCadenceFrameMeta* Meta = StateCache->FindFrameMeta(Slot);
			const FCadenceFrameMeta* Previous = StateCache->FindFrameMeta(Slot - 1);
			FCadenceSourceState FrameStart;
			FCadenceSourceState FrameEnd;
			if (!TestTrue(TEXT("stamped captures either side of the frame, each with the root's pose"), StepSeconds > 0.0 && Meta && Previous && Meta->ServerStamp != INDEX_NONE && Previous->ServerStamp != INDEX_NONE
				&& StateCache->ReadCapturedState(ClientTransform, Slot - 1, FrameStart) && StateCache->ReadCapturedState(ClientTransform, Slot, FrameEnd) && !FrameEnd.Opaque.IsEmpty()) || !Meta || !Previous)
			{
				return;
			}
			const FVector* ForwardPose = ProbeForwardPoses.Find(Slot - 1);
			if (!TestTrue(TEXT("the root moved over the frame and the forward handler read the pose the frame ended with"), ForwardPose && !FrameStart.Summary.X.Equals(FrameEnd.Summary.X, 1.0) && ForwardPose->Equals(FrameEnd.Summary.X, 0.01)) || !ForwardPose)
			{
				return;
			}
			const double PreviousInstant = static_cast<double>(Previous->ServerStamp) + Previous->CarrySeconds / StepSeconds;
			const double SlotInstant = static_cast<double>(Meta->ServerStamp) + Meta->CarrySeconds / StepSeconds;
			const double Instant = SlotInstant - 0.5 * (SlotInstant - PreviousInstant);
			const int64 Encoded = UCadenceSubsystem::EncodeStamp(FMath::FloorToInt64(Instant), Instant - FMath::FloorToDouble(Instant));
			int64 ServerStep = 0;
			double ServerFraction = 0.0;
			UCadenceSubsystem::DecodeStamp(Encoded, ServerStep, ServerFraction);
			const double Alpha = (static_cast<double>(ServerStep) + ServerFraction - PreviousInstant) / (SlotInstant - PreviousInstant);
			uint64 Mapped = 0;
			if (!TestTrue(TEXT("the server's instant maps onto the frame's capture"), StateCache->MapServerFrameToLocal(Encoded, Mapped) && Mapped == Slot)
				|| !TestTrue(TEXT("the state cache takes the actor's state"), StateCache->TryConsumeAuthoritativeState(Unit, static_cast<int32>(Encoded), Unit->GetActorLocation() + FVector(50.0, 0.0, 0.0), FQuat::Identity, nullptr, nullptr, nullptr, nullptr)))
			{
				return;
			}
			const int32 FirstRun = ProbeResimPoses.Num();
			MoveAndTick();

			TArray<FVector> PartPoses;
			FString Runs;
			ReadResimRunsOf(Slot - 1, FirstRun, PartPoses, Runs);
			const FVector AtInstant = FMath::Lerp(FrameStart.Summary.X, FrameEnd.Summary.X, Alpha);
			AddInfo(FString::Printf(TEXT("POSEINPARTS|frame=%llu|alpha=%.3f|start=%.2f|end=%.2f|atInstant=%.2f|resimRuns=%s"), static_cast<unsigned long long>(Slot - 1), Alpha, FrameStart.Summary.X.X, FrameEnd.Summary.X.X, AtInstant.X, *Runs));
			if (!TestEqual(TEXT("handler runs of the frame the state landed in: one per part"), PartPoses.Num(), 2))
			{
				return;
			}
			TestTrue(FString::Printf(TEXT("the part that ends at the server's instant reads the root where it stood at that instant (%.2f, read %.2f)"), AtInstant.X, PartPoses[0].X), PartPoses[0].Equals(AtInstant, 0.2));
			TestTrue(FString::Printf(TEXT("the part that ends the frame reads the pose the forward frame read (%.2f, read %.2f)"), ForwardPose->X, PartPoses[1].X), PartPoses[1].Equals(*ForwardPose, 0.05));
		});

		It("a part of a frame with no capture after it reads the movement-driven root between the captures either side of the server's instant", [this]()
		{
			/** Client frames shorter than the capture spacing: a capture stands for several frames, and the two captures read for a frame do not bracket it. */
			Fixture.FrameTimes.Reset(UE::Cadence::Tests::FFrameTimes::EMode::VariableFast);
			ON_SCOPE_EXIT
			{
				Fixture.BeforeFastClientFrame = nullptr;
				Fixture.FrameTimes = UE::Cadence::Tests::FFrameTimes();
			};
			if (!SetUpWorlds() || CadenceMode != UE::Cadence::Tests::ECadenceMode::VariableTick)
			{
				return;
			}
			UE::Cadence::Tests::FScopedGWorld Scope(Fixture.ClientContext.World);
			UWorld* World = Fixture.ClientContext.World;
			USceneComponent* Root = ClientCharacter->GetRootComponent();
			UCadenceStateCacheSubsystem* StateCache = UCadenceStateCacheSubsystem::GetActiveFor(World);
			APlayerController* Controller = Cast<APlayerController>(ClientCharacter->GetController());
			if (!TestTrue(TEXT("fixture has its autonomous root and state cache"), Root && StateCache && Controller) || !Root || !StateCache || !Controller)
			{
				return;
			}
			Fixture.CVars.SetInt(TEXT("cadence.ExternalPoseCache"), 1);
			AActor* Unit = World->SpawnActor<AActor>();
			USceneComponent* UnitRoot = Unit ? NewObject<USceneComponent>(Unit, TEXT("Root")) : nullptr;
			if (!TestNotNull(TEXT("client-only actor"), UnitRoot) || !Unit || !UnitRoot)
			{
				return;
			}
			Unit->SetRootComponent(UnitRoot);
			UnitRoot->RegisterComponent();
			if (!TestTrue(TEXT("client-only actor is tracked"), StateCache->RegisterActorSource(Unit) != INDEX_NONE))
			{
				return;
			}
			StateCache->TrackPredictedState(ClientTransform, IReplicatedMovementHandler::EPredictedAccess::Read);
			StateCache->SyncTrackedObjects();

			ProbeForwardPoses.Reset();
			ProbeResimPoses.Reset();
			const FTransform OriginalRootPose = Root->GetComponentTransform();
			APawn* SavedAcknowledgedPawn = Controller->AcknowledgedPawn;
			Controller->AcknowledgedPawn = nullptr;
			ON_SCOPE_EXIT
			{
				ClientProbe->OnRunBegin = nullptr;
				Controller->AcknowledgedPawn = SavedAcknowledgedPawn;
				Root->SetWorldTransform(OriginalRootPose, false, nullptr, ETeleportType::TeleportPhysics);
			};
			ClientProbe->OnRunBegin = [this](uint64 Frame, bool bResimulating)
			{
				const FVector Location = ClientTransform->GetLocalFTransformDirect().GetLocation();
				if (bResimulating)
				{
					ProbeResimPoses.Emplace(Frame, Location);
				}
				else
				{
					ProbeForwardPoses.Add(Frame, Location);
				}
			};
			/** The root moves before every client frame, so each frame reads one pose and a capture holds the pose of the frame it ends. */
			Fixture.BeforeFastClientFrame = [Root]()
			{
				Root->SetWorldLocation(Root->GetComponentLocation() + FVector(3.0, 0.0, 0.0), false, nullptr, ETeleportType::TeleportPhysics);
			};
			for (int32 Index = 0; Index < 12; ++Index)
			{
				Fixture.Tick();
			}

			/** A frame that starts at a capture and ends at none, with a server instant halfway into it that maps into it: the capture after the instant is a later frame's. */
			const double StepSeconds = UCadenceSubsystem::GetPhysicsStepSeconds(World);
			const uint64 Head = UCadenceSubsystem::GetCadenceFrameNumber(World);
			uint64 Frame = 0;
			uint64 LaterCapture = 0;
			int64 Encoded = 0;
			double FrameInstant = 0.0;
			double LaterInstant = 0.0;
			for (uint64 Back = 4; Back < 60 && Back < Head && Frame == 0; ++Back)
			{
				const uint64 Candidate = Head - Back;
				const FCadenceFrameMeta* EndMeta = StateCache->FindFrameMeta(Candidate + 1);
				const FCadenceFrameMeta* StartMeta = StateCache->FindFrameMeta(Candidate);
				const uint64 After = StateCache->SnapToCaptureFrame(Candidate + 1);
				const FCadenceFrameMeta* AfterMeta = StateCache->FindFrameMeta(After);
				if (StepSeconds <= 0.0 || !EndMeta || !StartMeta || !AfterMeta || EndMeta->ServerStamp == INDEX_NONE || StartMeta->ServerStamp == INDEX_NONE || AfterMeta->ServerStamp == INDEX_NONE
					|| StateCache->SnapToCaptureFrame(Candidate) != Candidate || After <= Candidate + 1 || After > Head || !ProbeForwardPoses.Contains(After - 1))
				{
					continue;
				}
				const double StartInstant = static_cast<double>(StartMeta->ServerStamp) + StartMeta->CarrySeconds / StepSeconds;
				const double EndInstant = static_cast<double>(EndMeta->ServerStamp) + EndMeta->CarrySeconds / StepSeconds;
				const double Instant = EndInstant - 0.5 * (EndInstant - StartInstant);
				const int64 Stamp = UCadenceSubsystem::EncodeStamp(FMath::FloorToInt64(Instant), Instant - FMath::FloorToDouble(Instant));
				uint64 Mapped = 0;
				if (EndInstant > StartInstant && StateCache->MapServerFrameToLocal(Stamp, Mapped) && Mapped == Candidate + 1)
				{
					Frame = Candidate;
					LaterCapture = After;
					Encoded = Stamp;
					FrameInstant = StartInstant;
					LaterInstant = static_cast<double>(AfterMeta->ServerStamp) + AfterMeta->CarrySeconds / StepSeconds;
				}
			}
			FCadenceSourceState CaptureBefore;
			FCadenceSourceState CaptureAfter;
			if (!TestTrue(TEXT("a stamped frame that starts at a capture and has none where it ends"), Frame != 0 && LaterInstant > FrameInstant)
				|| !TestTrue(TEXT("the captures either side of it hold the root"), StateCache->ReadCapturedState(ClientTransform, Frame, CaptureBefore) && StateCache->ReadCapturedState(ClientTransform, LaterCapture, CaptureAfter)))
			{
				return;
			}
			const FVector PhasePose = ProbeForwardPoses[LaterCapture - 1];
			int64 ServerStep = 0;
			double ServerFraction = 0.0;
			UCadenceSubsystem::DecodeStamp(Encoded, ServerStep, ServerFraction);
			const double Alpha = (static_cast<double>(ServerStep) + ServerFraction - FrameInstant) / (LaterInstant - FrameInstant);
			const FVector AtInstant = FMath::Lerp(CaptureBefore.Summary.X, CaptureAfter.Summary.X, Alpha);
			if (!TestTrue(TEXT("the root moved between the two captures"), !CaptureBefore.Summary.X.Equals(CaptureAfter.Summary.X, 1.0))
				|| !TestTrue(TEXT("the state cache takes the actor's state"), StateCache->TryConsumeAuthoritativeState(Unit, static_cast<int32>(Encoded), Unit->GetActorLocation() + FVector(50.0, 0.0, 0.0), FQuat::Identity, nullptr, nullptr, nullptr, nullptr)))
			{
				return;
			}
			const int32 FirstRun = ProbeResimPoses.Num();
			Fixture.Tick();

			TArray<FVector> PartPoses;
			FString Runs;
			ReadResimRunsOf(Frame, FirstRun, PartPoses, Runs);
			AddInfo(FString::Printf(TEXT("POSEINPARTS|sparse|frame=%llu|laterCapture=%llu|alpha=%.3f|before=%.2f|after=%.2f|atInstant=%.2f|phasePose=%.2f|resimRuns=%s"), static_cast<unsigned long long>(Frame), static_cast<unsigned long long>(LaterCapture), Alpha, CaptureBefore.Summary.X.X, CaptureAfter.Summary.X.X, AtInstant.X, PhasePose.X, *Runs));
			if (!TestEqual(TEXT("handler runs of the frame the state landed in: one per part"), PartPoses.Num(), 2))
			{
				return;
			}
			TestTrue(FString::Printf(TEXT("the part that ends at the server's instant reads the root where it stood at that instant, between the two captures (%.2f, read %.2f)"), AtInstant.X, PartPoses[0].X), PartPoses[0].Equals(AtInstant, 0.2));
			TestTrue(FString::Printf(TEXT("the part that ends the frame reads the pose the frame's phases are replayed with (%.2f, read %.2f)"), PhasePose.X, PartPoses[1].X), PartPoses[1].Equals(PhasePose, 0.05));
		});

		It("actor movement mirrors with actor callback access isolation", [this]()
		{
			if (!SetUpWorlds())
			{
				return;
			}
			UE::Cadence::Tests::FScopedGWorld Scope(Fixture.ClientContext.World);
			IConsoleVariable* TrackPredictedReads = IConsoleManager::Get().FindConsoleVariable(TEXT("cadence.StateCache.TrackPredictedReads"));
			if (!TestNotNull(TEXT("predicted read tracking option exists"), TrackPredictedReads))
			{
				return;
			}
			Fixture.CVars.SetInt(TEXT("cadence.StateCache.TrackPredictedReads"), 1);
			if (!TestEqual(TEXT("predicted read tracking is enabled"), TrackPredictedReads->GetInt(), 1))
			{
				return;
			}
			if (!TestNotNull(TEXT("bridge read policy exists"), IConsoleManager::Get().FindConsoleVariable(TEXT("SceneGraph.Predicts.TransformBridgeRead")))
				|| !TestNotNull(TEXT("bridge write policy exists"), IConsoleManager::Get().FindConsoleVariable(TEXT("SceneGraph.Predicts.TransformBridgeWrite"))))
			{
				return;
			}
			Fixture.CVars.SetInt(TEXT("SceneGraph.Predicts.TransformBridgeRead"), 2);
			Fixture.CVars.SetInt(TEXT("SceneGraph.Predicts.TransformBridgeWrite"), 2);
			USceneComponent* Root = ClientCharacter->GetRootComponent();
			if (!TestNotNull(TEXT("client actor root"), Root))
			{
				return;
			}
			UWorld* World = Root->GetWorld();
			IReplicatedMovementHandler* Previous = World->GetReplicatedMovementHandler();
			if (!TestNotNull(TEXT("real client movement handler is installed"), Previous))
			{
				return;
			}
			UCadenceStateCacheSubsystem* StateCache = UCadenceStateCacheSubsystem::GetActiveFor(World);
			if (!TestNotNull(TEXT("client state cache for CMC mirror"), StateCache)
				|| !TestTrue(TEXT("CMC source accepts read registration"), StateCache->TrackPredictedState(ClientTransform, IReplicatedMovementHandler::EPredictedAccess::Read)))
			{
				return;
			}
			StateCache->SyncTrackedObjects();
			if (!TestTrue(TEXT("CMC mirror control is already tracked"), StateCache->IsTracked(ClientTransform)))
			{
				return;
			}
			FTrackingMovementHandler Handler(*Previous, ClientTransform);
			World->ClearReplicatedMovementHandler(Previous);
			World->SetReplicatedMovementHandler(&Handler);
			ON_SCOPE_EXIT
			{
				World->ClearReplicatedMovementHandler(&Handler);
				World->SetReplicatedMovementHandler(Previous);
			};
			auto MoveRootWithTracking = [Root, &Handler](const FVector& MoveDelta) -> FIntPoint
			{
				const FIntPoint BeforeAccesses(Handler.Writes, Handler.Reads);
				Root->SetWorldLocation(Root->GetComponentLocation() + MoveDelta, false, nullptr, ETeleportType::TeleportPhysics);
				return FIntPoint(Handler.Writes, Handler.Reads) - BeforeAccesses;
			};
			int32 ActorCallbacks = 0;
			FIntPoint PredictedAccesses(INDEX_NONE, INDEX_NONE);
			bool bInMove = false;
			FTransform ActorCallbackRead, Before, After;
			const FVector Delta(125.0, 0.0, 0.0);
			AddExpectedError(TEXT("under its predicts access policy"), EAutomationExpectedErrorFlags::Contains, 1);
			FDelegateHandle Handle = Root->TransformUpdated.AddLambda([this, &bInMove, &ActorCallbacks, &ActorCallbackRead](USceneComponent*, EUpdateTransformFlags, ETeleportType)
			{
				if (bInMove)
				{
					++ActorCallbacks;
					ActorCallbackRead = ClientTransform->GetGlobalFTransform();
				}
			});
			ON_SCOPE_EXIT
			{
				Root->TransformUpdated.Remove(Handle);
			};
			RunInClientPredicts([this, &Before, &bInMove, &MoveRootWithTracking, &PredictedAccesses, Delta, &After]()
			{
				if (!TestTrue(TEXT("mirror runs in real client predicts"), VersePredicts().IsRunningInClientPredictsContext()))
				{
					return;
				}
				Before = ClientTransform->GetGlobalFTransformDirect();
				bInMove = true;
				PredictedAccesses = MoveRootWithTracking(Delta);
				bInMove = false;
				After = ClientTransform->GetGlobalFTransformDirect();
			});
			Root->TransformUpdated.Remove(Handle);
			TestEqual(TEXT("root movement invoked the actor gameplay callback once"), ActorCallbacks, 1);
			TestTrue(TEXT("actor callback gameplay read remained refused"), ActorCallbackRead.Equals(FTransform::Identity));
			TestTrue(TEXT("bridge mirrored the root displacement, not an identity pose"), After.GetLocation().Equals(Before.GetLocation() + Delta, 0.01));
			TestEqual(TEXT("predicted mirror does not mark the target transform written"), PredictedAccesses.X, 0);
			TestEqual(TEXT("refused actor callback read did not track the target"), PredictedAccesses.Y, 0);
			TestTrue(TEXT("mirror preserves root movement ownership"), ClientCharacter->GetCharacterMovement() && ClientCharacter->GetRootComponent()
				&& ClientCharacter->GetCharacterMovement()->UpdatedComponent == ClientCharacter->GetRootComponent());

			if (!TestFalse(TEXT("ordinary mirror move is outside client predicts"), VersePredicts().IsRunningInClientPredictsContext()))
			{
				return;
			}
			const FTransform BeforeOrdinaryMove = ClientTransform->GetGlobalFTransformDirect();
			const FIntPoint OrdinaryAccesses = MoveRootWithTracking(Delta);
			TestEqual(TEXT("ordinary mirror writes no predicted target state"), OrdinaryAccesses.X, 0);
			TestEqual(TEXT("ordinary mirror reads no predicted target state"), OrdinaryAccesses.Y, 0);
			TestTrue(TEXT("ordinary bridge move still mirrors a changed pose"), ClientTransform->GetGlobalFTransformDirect().GetLocation().Equals(BeforeOrdinaryMove.GetLocation() + Delta, 0.01));
			TestTrue(TEXT("ordinary mirror preserves root movement ownership"), ClientCharacter->GetCharacterMovement() && ClientCharacter->GetRootComponent()
				&& ClientCharacter->GetCharacterMovement()->UpdatedComponent == ClientCharacter->GetRootComponent());
			const uint64 Frame = UCadenceSubsystem::GetCadenceFrameNumber(World) + 1;
			StateCache->CaptureFrame(Frame, World->GetTimeSeconds());
			FCadenceSourceState Captured;
			if (TestTrue(TEXT("registered CMC source continues capturing"), StateCache->ReadCapturedState(ClientTransform, Frame, Captured)))
			{
				TestTrue(TEXT("CMC capture reflects mirrored pose"), Captured.Summary.X.Equals(ClientTransform->GetLocalFTransform().GetLocation(), 0.01));
			}
		});
	});
}

} // namespace CadenceSceneGraphTests

#endif // WITH_EDITOR && WITH_AUTOMATION_WORKER
