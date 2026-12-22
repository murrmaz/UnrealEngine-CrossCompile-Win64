// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "CadenceTestWorlds.h"
#include "Entity.h"
#include "EntityTestUtils.h"
#include "Engine/World.h"
#include "IVersePredictsModule.h"
#include "KeyframedMovementComponent.h"
#include "Misc/AutomationTest.h"
#include "Misc/ScopeExit.h"
#include "PredictsTransformProbe.h"
#include "ReplicationEntityComponent.h"
#include "SimulationEntity.h"
#include "Tests/EnsureScope.h"
#include "Tests/NetTestHelpers.h"
#include "TransformEntityComponent.h"

#if WITH_EDITOR && WITH_AUTOMATION_WORKER

namespace CadenceSceneGraphTests
{

BEGIN_DEFINE_CADENCE_SPEC(FKeyframedMovementTransformPolicyTests, UE::Cadence::Tests::FSpecBase, "Cadence.SceneGraph.KeyframedMovementTransformPolicy", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

	FSetupEntityNetTests SetupNetTests;
	verse::entity* ServerProbeEntity = nullptr;
	verse::predicts_transform_probe* ClientProbe = nullptr;
	TArray<verse::entity*> ClientEntities;

	bool SetUpWorlds()
	{
		Fixture.CVars.SetInt(TEXT("Verse.Predicts.Enabled"), 1);
		Fixture.CVars.SetInt(TEXT("SceneGraph.Predicts.TransformRead"), 0);
		Fixture.CVars.SetInt(TEXT("SceneGraph.Predicts.TransformWrite"), 0);
		SetupNetTests.SetReplicationSystem(EReplicationSystem::Iris);
		SetupNetTests.BeforeEach();
		UE::Cadence::Tests::FFixtureOptions Options = FixtureOptions();
		Options.OnWorldsCreated = [this](UE::Net::FTestWorlds& Worlds)
		{
			SetupNetTests.OnTestWorldCreated(Worlds);
			/** After the mode defaults, before the first network tick: the policy specs run with the physics resim left to physics. */
			Fixture.CVars.SetInt(TEXT("cadence.CoupledPhysics"), 0);
		};
		if (!Fixture.SetUp(*this, Options))
		{
			return false;
		}
		{
			UE::Cadence::Tests::FScopedGWorld Scope(Fixture.ServerContext.World);
			verse::simulation_entity* Sim = ASimulationEntity::GetSimulationEntity(Fixture.ServerContext.World, Fixture.ServerContext.World->PersistentLevel);
			ServerProbeEntity = Sim ? FEntityAutomationAccess::CreateEntity(Sim) : nullptr;
			if (!TestNotNull(TEXT("server probe entity"), ServerProbeEntity))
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
			if (verse::entity* ProbeEntity = Fixture.TestWorld->FindReplicatedObjectOnClient(ServerProbeEntity, Fixture.ClientId))
			{
				ClientProbe = ProbeEntity->GetComponentByType<verse::predicts_transform_probe>();
				if (ClientProbe)
				{
					return true;
				}
			}
		}
		return TestTrue(TEXT("probe replicated to the client"), false);
	}

	// [Claude] A client-only entity, so nothing the server replicates touches its transform or its policies.
	verse::entity* CreateClientEntity()
	{
		verse::entity* Entity = nullptr;
		if (verse::simulation_entity* Sim = ASimulationEntity::GetSimulationEntity(Fixture.ClientContext.World, Fixture.ClientContext.World->PersistentLevel))
		{
			Entity = FEntityAutomationAccess::CreateEntity(Sim);
		}
		if (TestNotNull(TEXT("client entity"), Entity))
		{
			ClientEntities.Add(Entity);
		}
		return Entity;
	}

	bool TestPolicies(const TCHAR* What, const verse::transform_component& Transform, UE::EPredictsTransformAccessPolicy ExpectedRead, UE::EPredictsTransformAccessPolicy ExpectedWrite)
	{
		UE::EPredictsTransformAccessPolicy ReadPolicy;
		UE::EPredictsTransformAccessPolicy WritePolicy;
		Transform.GetPredictsTransformAccessPolicies(ReadPolicy, WritePolicy);
		return TestTrue(FString::Printf(TEXT("%s (read selector %u, write selector %u)"), What, static_cast<uint32>(ReadPolicy), static_cast<uint32>(WritePolicy)),
			ReadPolicy == ExpectedRead && WritePolicy == ExpectedWrite);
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
		// [Claude] A native callback can return after the VM aborts, so only this invocation's Verse end proves it completed.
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

	// [Claude] Policies 0 through 2 only. An abort or a runtime error ends the handler before the checks run.
	bool CheckTransformAccess(verse::transform_component* Transform, int32 ExpectedReadPolicy, int32 ExpectedWritePolicy)
	{
		return RunInClientPredicts([this, Transform, ExpectedReadPolicy, ExpectedWritePolicy]()
		{
			const FTransform Before = Transform->GetGlobalFTransformDirect();
			TestFalse(TEXT("target pose distinguishes an identity refusal"), Before.Equals(FTransform::Identity));
			const FTransform Read = Transform->GetGlobalFTransform();
			FTransform Requested = Before;
			Requested.AddToTranslation(FVector(75.0, 0.0, 0.0));
			Transform->SetGlobalFTransform(Requested);
			TestTrue(TEXT("read follows its policy"), Read.Equals(ExpectedReadPolicy < 2 ? Before : FTransform::Identity));
			TestTrue(TEXT("write follows its policy"), Transform->GetGlobalFTransformDirect().Equals(ExpectedWritePolicy < 2 ? Requested : Before));
		});
	}

	void ExpectRefusal(const TCHAR* Access, const verse::entity* Entity)
	{
		AddExpectedMessagePlain(FString::Printf(TEXT("<predicts> code can't %s the transform of %s under its predicts access policy."), Access, *GetNameSafe(Entity)),
			ELogVerbosity::Warning, EAutomationExpectedMessageFlags::Exact, 1);
	}

	void TearDownWorlds()
	{
		for (verse::entity* Entity : ClientEntities)
		{
			if (IsValid(Entity))
			{
				FEntityAutomationAccess::Shutdown(Entity, Fixture.ClientContext.World);
			}
		}
		ClientEntities.Reset();
		if (ClientProbe)
		{
			ClientProbe->OnRunBegin = nullptr;
			ClientProbe->OnRunEnd = nullptr;
		}
		FEnsureScope IgnoreTeardown([](const FEnsureHandlerArgs& Args)
		{
			return FCStringAnsi::Strstr(Args.Expression, "IsServerWorld(GWorld)") != nullptr;
		});
		Fixture.TearDown();
		VersePredicts().ResetAllDataAndCallbacks();
		SetupNetTests.AfterEach();
		ServerProbeEntity = nullptr;
		ClientProbe = nullptr;
	}

END_DEFINE_CADENCE_SPEC(FKeyframedMovementTransformPolicyTests)

void FKeyframedMovementTransformPolicyTests::Define()
{
	using UE::EPredictsTransformAccessPolicy;

	AfterEach([this]()
	{
		TearDownWorlds();
	});
	DefineForEachCadenceMode([this]()
	{
		It("denies client predicts access to a keyframed transform by default, and leaves an ordinary transform alone", [this]()
		{
			if (!SetUpWorlds())
			{
				return;
			}
			UE::Cadence::Tests::FScopedGWorld Scope(Fixture.ClientContext.World);
			verse::entity* Keyframed = CreateClientEntity();
			verse::entity* Ordinary = CreateClientEntity();
			if (Keyframed && Ordinary)
			{
				Keyframed->CreateComponentNative<verse::keyframed_movement_component>();
				verse::transform_component* KeyframedTransform = Keyframed->GetComponentByType<verse::transform_component>();
				verse::transform_component* OrdinaryTransform = Ordinary->CreateComponentNative<verse::transform_component>();
				if (TestNotNull(TEXT("keyframed transform"), KeyframedTransform) && TestNotNull(TEXT("ordinary transform"), OrdinaryTransform))
				{
					TestPolicies(TEXT("a keyframed transform raises a Verse runtime error by default"), *KeyframedTransform, EPredictsTransformAccessPolicy::RuntimeError, EPredictsTransformAccessPolicy::RuntimeError);
					TestPolicies(TEXT("an ordinary transform keeps the native default"), *OrdinaryTransform, EPredictsTransformAccessPolicy::Default, EPredictsTransformAccessPolicy::Default);
					OrdinaryTransform->SetGlobalFTransform(FTransform(FVector(350.0, 125.0, 75.0)));
					CheckTransformAccess(OrdinaryTransform, 0, 0);
				}
			}
		});

		for (const bool bWrite : {false, true})
		{
			It(bWrite ? TEXT("raises a Verse runtime error on a default predicted write of a keyframed transform") : TEXT("raises a Verse runtime error on a default predicted read of a keyframed transform"), [this, bWrite]()
			{
				if (!SetUpWorlds())
				{
					return;
				}
				UE::Cadence::Tests::FScopedGWorld Scope(Fixture.ClientContext.World);
				verse::entity* Keyframed = CreateClientEntity();
				verse::transform_component* Transform = Keyframed && Keyframed->CreateComponentNative<verse::keyframed_movement_component>()
					? Keyframed->GetComponentByType<verse::transform_component>() : nullptr;
				if (TestNotNull(TEXT("keyframed transform"), Transform))
				{
					Transform->SetGlobalFTransform(FTransform(FVector(350.0, 125.0, 75.0)));
					AddExpectedError(FString::Printf(TEXT("<predicts> code can't %s the transform of "), bWrite ? TEXT("write") : TEXT("read")), EAutomationExpectedErrorFlags::Contains, 0);
					const TSharedRef<int32> Begins = MakeShared<int32>(0);
					const TSharedRef<int32> Ends = MakeShared<int32>(0);
					ON_SCOPE_EXIT
					{
						ClientProbe->OnRunBegin = nullptr;
						ClientProbe->OnRunEnd = nullptr;
					};
					ClientProbe->OnRunBegin = [Transform, bWrite, Begins](uint64, bool)
					{
						++*Begins;
						if (bWrite)
						{
							Transform->SetGlobalFTransform(FTransform(FVector(425.0, 125.0, 75.0)));
						}
						else
						{
							Transform->GetGlobalFTransform();
						}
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
				}
			});
		}

		It("gates client predicts access under the keyframed movement cvars", [this]()
		{
			if (!SetUpWorlds())
			{
				return;
			}
			UE::Cadence::Tests::FScopedGWorld Scope(Fixture.ClientContext.World);
			if (verse::entity* Keyframed = CreateClientEntity())
			{
				Fixture.CVars.SetInt(TEXT("SceneGraph.Predicts.KeyframedMovementTransformRead"), 2);
				Fixture.CVars.SetInt(TEXT("SceneGraph.Predicts.KeyframedMovementTransformWrite"), 0);
				verse::keyframed_movement_component* Movement = Keyframed->CreateComponentNative<verse::keyframed_movement_component>();
				verse::transform_component* Transform = Keyframed->GetComponentByType<verse::transform_component>();
				if (TestNotNull(TEXT("keyframed movement component"), Movement) && TestNotNull(TEXT("keyframed transform"), Transform))
				{
					Transform->SetGlobalFTransform(FTransform(FRotator(0.0, 25.0, 0.0), FVector(350.0, 125.0, 75.0)));
					ExpectRefusal(TEXT("read"), Keyframed);
					if (CheckTransformAccess(Transform, 2, 0))
					{
						// [Claude] The cvars are read when a component begins simulating, so the new values need a new component.
						Movement->RemoveFromEntity();
						Fixture.CVars.SetInt(TEXT("SceneGraph.Predicts.KeyframedMovementTransformRead"), 0);
						Fixture.CVars.SetInt(TEXT("SceneGraph.Predicts.KeyframedMovementTransformWrite"), 2);
						if (TestNotNull(TEXT("replacement keyframed movement component"), Keyframed->CreateComponentNative<verse::keyframed_movement_component>()))
						{
							ExpectRefusal(TEXT("write"), Keyframed);
							CheckTransformAccess(Transform, 0, 2);
						}
					}
				}
			}
		});

		It("restores the transform's own policies once it leaves its entity", [this]()
		{
			if (!SetUpWorlds())
			{
				return;
			}
			UE::Cadence::Tests::FScopedGWorld Scope(Fixture.ClientContext.World);
			if (verse::entity* Entity = CreateClientEntity())
			{
				verse::transform_component* Transform = Entity->CreateComponentNative<verse::transform_component>();
				if (TestNotNull(TEXT("transform added ahead of the keyframed movement component"), Transform))
				{
					Transform->SetPredictsTransformAccessPolicies(EPredictsTransformAccessPolicy::Warn, EPredictsTransformAccessPolicy::Skip);
					verse::keyframed_movement_component* Movement = Entity->CreateComponentNative<verse::keyframed_movement_component>();
					if (TestNotNull(TEXT("keyframed movement component"), Movement)
						&& TestPolicies(TEXT("the keyframed policies replace the transform's own"), *Transform, EPredictsTransformAccessPolicy::RuntimeError, EPredictsTransformAccessPolicy::RuntimeError))
					{
						Movement->RemoveFromEntity();
						TestPolicies(TEXT("removal restores the transform's own policies"), *Transform, EPredictsTransformAccessPolicy::Warn, EPredictsTransformAccessPolicy::Skip);
					}
				}
			}
		});
	});
}

} // namespace CadenceSceneGraphTests

#endif // WITH_EDITOR && WITH_AUTOMATION_WORKER
