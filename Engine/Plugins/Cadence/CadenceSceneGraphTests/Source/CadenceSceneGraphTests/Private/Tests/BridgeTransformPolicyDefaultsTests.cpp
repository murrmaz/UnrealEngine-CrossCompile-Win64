// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "ActorEntitySubsystem.h"
#include "Cadence/CadenceSubsystem.h"
#include "CadenceTestWorlds.h"
#include "Components/SceneComponent.h"
#include "Entity.h"
#include "EntityTestUtils.h"
#include "Engine/World.h"
#include "GameFramework/Character.h"
#include "GameFramework/CharacterMovementComponent.h"
#include "GameFramework/PlayerController.h"
#include "HAL/IConsoleManager.h"
#include "IVersePredictsModule.h"
#include "Misc/AutomationTest.h"
#include "Misc/ScopeExit.h"
#include "PredictsTransformProbe.h"
#include "ReplicationEntityComponent.h"
#include "SimulationEntity.h"
#include "TagComponent.h"
#include "Tests/EnsureScope.h"
#include "Tests/NetTestHelpers.h"
#include "TransformEntityComponent.h"
#include "UObject/UnrealType.h"

#if WITH_EDITOR && WITH_AUTOMATION_WORKER

namespace CadenceSceneGraphTests
{

// A separate probe entity keeps its own predicted transform out of the bridge under test.
BEGIN_DEFINE_CADENCE_SPEC(FBridgeTransformPolicyDefaultsTests, UE::Cadence::Tests::FSpecBase, "Cadence.SceneGraph.TransformBridgePolicyDefaults", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

	FSetupEntityNetTests SetupNetTests;
	bool bSetupStarted = false;
	ACharacter* ServerCharacter = nullptr;
	ACharacter* ClientCharacter = nullptr;
	verse::entity* ServerProbeEntity = nullptr;
	verse::predicts_transform_probe* ClientProbe = nullptr;
	verse::transform_component* ClientTransform = nullptr;
	int32 ReadOverride = -1;
	int32 WriteOverride = -1;
	struct FSavedRules
	{
		TWeakObjectPtr<UActorEntitySubsystem> Subsystem;
		TArray<FActorEntityInteropRules> Rules;
	};
	TArray<FSavedRules> SavedRules;

	bool SetRule(UWorld* World)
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
		SavedRules.Add({Subsystem, Rules});
		Rules.RemoveAll([](const FActorEntityInteropRules& Rule)
		{
			return Rule.ActorClass.Get() == ACharacter::StaticClass();
		});
		FActorEntityInteropRules Rule;
		Rule.ActorClass = ACharacter::StaticClass();
		Rule.ActorEntityConsidered = EConsideredForActorEntityInterop::Partial;
		Rule.RestrictedEntityComponents.Add(verse::tag_component::StaticClass());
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
		bSetupStarted = true;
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

	void TearDownWorlds()
	{
		if (ClientProbe)
		{
			ClientProbe->OnRunBegin = nullptr;
			ClientProbe->OnRunEnd = nullptr;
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
		if (bSetupStarted)
		{
			FEnsureScope IgnoreTeardown([](const FEnsureHandlerArgs& Args)
			{
				return FCStringAnsi::Strstr(Args.Expression, "IsServerWorld(GWorld)") != nullptr;
			});
			Fixture.TearDown();
			VersePredicts().ResetAllDataAndCallbacks();
			SetupNetTests.AfterEach();
			bSetupStarted = false;
		}
		ServerCharacter = nullptr;
		ClientCharacter = nullptr;
		ServerProbeEntity = nullptr;
		ClientProbe = nullptr;
		ClientTransform = nullptr;
		ReadOverride = -1;
		WriteOverride = -1;
	}

END_DEFINE_CADENCE_SPEC(FBridgeTransformPolicyDefaultsTests)

void FBridgeTransformPolicyDefaultsTests::Define()
{
	AfterEach([this]()
	{
		TearDownWorlds();
	});
	DefineForEachCadenceMode([this]()
	{
		auto CheckDefaults = [this]()
		{
			IConsoleVariable* Read = IConsoleManager::Get().FindConsoleVariable(TEXT("SceneGraph.Predicts.TransformBridgeRead"));
			IConsoleVariable* Write = IConsoleManager::Get().FindConsoleVariable(TEXT("SceneGraph.Predicts.TransformBridgeWrite"));
			if (!TestTrue(TEXT("bridge policy variables exist"), Read && Write) || !Read || !Write)
			{
				return false;
			}
			const bool bReadDefault = TestEqual(TEXT("bridge read is 4 before fixture changes"), Read->GetInt(), 4);
			const bool bWriteDefault = TestEqual(TEXT("bridge write is 4 before fixture changes"), Write->GetInt(), 4);
			const bool bRegisteredReadDefault = TestEqual(TEXT("bridge read constructor default is 4"), Read->GetDefaultValue(), FString(TEXT("4")));
			const bool bRegisteredWriteDefault = TestEqual(TEXT("bridge write constructor default is 4"), Write->GetDefaultValue(), FString(TEXT("4")));
			IConsoleVariable* PawnRead = IConsoleManager::Get().FindConsoleVariable(TEXT("SceneGraph.Predicts.PawnTransformRead"));
			if (!TestNotNull(TEXT("pawn read policy variable exists"), PawnRead))
			{
				return false;
			}
			const bool bPawnReadDefault = TestEqual(TEXT("pawn read is 0 before fixture changes"), PawnRead->GetInt(), 0);
			const bool bRegisteredPawnReadDefault = TestEqual(TEXT("pawn read constructor default is 0"), PawnRead->GetDefaultValue(), FString(TEXT("0")));
			return bReadDefault && bWriteDefault && bRegisteredReadDefault && bRegisteredWriteDefault && bPawnReadDefault && bRegisteredPawnReadDefault;
		};

		It("default allows native predicted read of a pawn root", [this, CheckDefaults]()
		{
			if (!CheckDefaults() || !SetUpWorlds())
			{
				return;
			}
			Fixture.CVars.SetInt(TEXT("SceneGraph.Predicts.OriginTransformRead"), 0);
			const TSharedRef<int32> Begins = MakeShared<int32>(0);
			const TSharedRef<int32> Ends = MakeShared<int32>(0);
			const TSharedRef<bool> bReadsMatched = MakeShared<bool>(true);
			const TSharedRef<bool> bSawPose = MakeShared<bool>(false);
			ON_SCOPE_EXIT
			{
				ClientProbe->OnRunBegin = nullptr;
				ClientProbe->OnRunEnd = nullptr;
			};
			ClientProbe->OnRunBegin = [this, Begins, bReadsMatched, bSawPose](uint64, bool)
			{
				++*Begins;
				const FTransform Expected = ClientTransform->GetGlobalFTransformDirect();
				*bReadsMatched &= ClientTransform->GetGlobalFTransform().Equals(Expected);
				*bSawPose |= !Expected.Equals(FTransform::Identity);
			};
			ClientProbe->OnRunEnd = [Ends](uint64, bool)
			{
				++*Ends;
			};
			for (int32 Tick = 0; Tick < 120; ++Tick)
			{
				Fixture.Tick();
			}
			TestTrue(TEXT("client entered predicted handler"), *Begins > 0);
			TestTrue(TEXT("allowed handler completed"), *Ends > 0);
			TestTrue(TEXT("nonidentity pose distinguishes a refused read"), *bSawPose);
			TestTrue(TEXT("every read saw the bridged pose"), *bReadsMatched);
		});

		It("pawn read policy -1 falls back to rejecting native predicted read", [this, CheckDefaults]()
		{
			if (!CheckDefaults())
			{
				return;
			}
			Fixture.CVars.SetInt(TEXT("SceneGraph.Predicts.PawnTransformRead"), -1);
			if (!SetUpWorlds())
			{
				return;
			}
			Fixture.CVars.SetInt(TEXT("SceneGraph.Predicts.OriginTransformRead"), 0);
			const TSharedRef<int32> Begins = MakeShared<int32>(0);
			const TSharedRef<int32> Ends = MakeShared<int32>(0);
			AddExpectedError(TEXT("under its predicts access policy"), EAutomationExpectedErrorFlags::Contains, 0);
			ON_SCOPE_EXIT
			{
				ClientProbe->OnRunBegin = nullptr;
				ClientProbe->OnRunEnd = nullptr;
			};
			ClientProbe->OnRunBegin = [this, Begins](uint64, bool)
			{
				++*Begins;
				ClientTransform->GetGlobalFTransform();
			};
			ClientProbe->OnRunEnd = [Ends](uint64, bool)
			{
				++*Ends;
			};
			for (int32 Tick = 0; Tick < 120; ++Tick)
			{
				Fixture.Tick();
			}
			TestTrue(TEXT("client entered predicted handler"), *Begins > 0);
			TestTrue(TEXT("the runtime error aborted only its own run: later runs entered the handler"), *Begins > 1);
			TestEqual(TEXT("rejected handler did not complete"), *Ends, 0);
		});

		It("default rejects native predicted write", [this, CheckDefaults]()
		{
			if (!CheckDefaults() || !SetUpWorlds())
			{
				return;
			}
			Fixture.CVars.SetInt(TEXT("SceneGraph.Predicts.OriginTransformWrite"), 0);
			const TSharedRef<int32> Begins = MakeShared<int32>(0);
			const TSharedRef<int32> Ends = MakeShared<int32>(0);
			const TSharedRef<FTransform> Before = MakeShared<FTransform>();
			const TSharedRef<FTransform> After = MakeShared<FTransform>();
			AddExpectedError(TEXT("<predicts> code can't write the transform of "), EAutomationExpectedErrorFlags::Contains, 0);
			ON_SCOPE_EXIT
			{
				ClientProbe->OnRunBegin = nullptr;
				ClientProbe->OnRunEnd = nullptr;
			};
			ClientProbe->OnRunBegin = [this, Begins, Before, After](uint64, bool)
			{
				++*Begins;
				*Before = ClientTransform->GetGlobalFTransformDirect();
				ON_SCOPE_EXIT
				{
					*After = ClientTransform->GetGlobalFTransformDirect();
				};
				FTransform Changed = *Before;
				Changed.AddToTranslation(FVector(500.0, 0.0, 0.0));
				ClientTransform->SetGlobalFTransform(Changed);
			};
			ClientProbe->OnRunEnd = [Ends](uint64, bool)
			{
				++*Ends;
			};
			for (int32 Tick = 0; Tick < 120; ++Tick)
			{
				Fixture.Tick();
			}
			TestTrue(TEXT("client entered predicted handler"), *Begins > 0);
			TestTrue(TEXT("the runtime error aborted only its own run: later runs entered the handler"), *Begins > 1);
			TestEqual(TEXT("rejected handler did not complete"), *Ends, 0);
			TestTrue(TEXT("refused write did not change transform"), Before->Equals(*After));
		});

		It("default rejects Verse predicted setter", [this, CheckDefaults]()
		{
			if (!CheckDefaults() || !SetUpWorlds())
			{
				return;
			}
			Fixture.CVars.SetInt(TEXT("SceneGraph.Predicts.OriginTransformWrite"), 0);
			const TSharedRef<int32> Begins = MakeShared<int32>(0);
			const TSharedRef<int32> Ends = MakeShared<int32>(0);
			AddExpectedError(TEXT("<predicts> code can't write the transform of "), EAutomationExpectedErrorFlags::Contains, 0);
			ON_SCOPE_EXIT
			{
				ClientProbe->OriginWriteEntity.Reset();
				ClientProbe->OnRunBegin = nullptr;
				ClientProbe->OnRunEnd = nullptr;
			};
			ClientProbe->OriginWriteEntity = ClientTransform->GetEntity();
			ClientProbe->OnRunBegin = [Begins](uint64, bool)
			{
				++*Begins;
			};
			ClientProbe->OnRunEnd = [Ends](uint64, bool)
			{
				++*Ends;
			};
			for (int32 Tick = 0; Tick < 120; ++Tick)
			{
				Fixture.Tick();
			}
			const int32 Writes = ClientProbe->CountAccesses(EPredictedTransformTarget::OriginWrite, false) + ClientProbe->CountAccesses(EPredictedTransformTarget::OriginWrite, true);
			TestTrue(TEXT("client entered predicted handler"), *Begins > 0);
			TestTrue(TEXT("the runtime error aborted only its own run: later runs entered the handler"), *Begins > 1);
			TestEqual(TEXT("rejected handler did not complete"), *Ends, 0);
			TestEqual(TEXT("Verse setter did not return to record an access"), Writes, 0);
		});
	});
}

} // namespace CadenceSceneGraphTests

#endif // WITH_EDITOR && WITH_AUTOMATION_WORKER
