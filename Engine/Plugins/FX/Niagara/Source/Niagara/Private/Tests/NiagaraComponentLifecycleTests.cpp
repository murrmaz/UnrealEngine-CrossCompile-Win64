// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "Components/SceneComponent.h"
#include "Engine/Engine.h"
#include "Engine/World.h"
#include "EngineModule.h"
#include "HAL/PlatformProcess.h"
#include "NiagaraSoloReasonEnum.h"
#include "Async/TaskGraphInterfaces.h"
#include "ComponentRecreateRenderStateContext.h"
#include "Engine/Level.h"
#include "HAL/PlatformTime.h"
#include "Misc/App.h"
#include "RendererInterface.h"
#include "RenderingThread.h"
#include "SceneInterface.h"
#include "GameFramework/Actor.h"
#include "GameFramework/WorldSettings.h"
#include "NiagaraCommon.h"
#include "NiagaraComponent.h"
#include "NiagaraComponentPool.h"
#include "NiagaraComputeExecutionContext.h"
#include "NiagaraComponentLifecycleTestTypes.h"
#include "NiagaraEmitterInstance.h"
#include "NiagaraEmitterInstanceImpl.h"
#include "NiagaraFunctionLibrary.h"
#include "NiagaraRuntimeTestWorld.h"
#include "NiagaraSystem.h"
#include "NiagaraSystemInstance.h"
#include "NiagaraSystemInstanceController.h"
#include "NiagaraWorldManager.h"
#include "UObject/Package.h"
#include "UObject/StrongObjectPtr.h"
#include "UObject/UObjectIterator.h"
#include "UObject/UnrealType.h"

namespace NiagaraComponentLifecycleTestsLocal
{
	using namespace UE::Niagara::RuntimeTest;

	/** One-shot burst template: it spawns once and then completes on its own, which the completion cases rely on. */
	const TCHAR* const DirectionalBurstPath = TEXT("/Niagara/DefaultAssets/Templates/Systems/DirectionalBurst.DirectionalBurst");

	/** Plugin system whose emitter scripts read float user parameters, so a user value has an execution store to reach. */
	const TCHAR* const UserParameterSystemPath = TEXT("/Niagara/VectorFields/VectorFieldVisualizationSystem.VectorFieldVisualizationSystem");

	constexpr float TickStep = 1.0f / 30.0f;

	/** Bound on every wait for completion (20 simulated seconds); a burst that has not finished by then never will. */
	constexpr int32 MaxCompletionTicks = 600;

	/** Observes every OnSystemFinished broadcast through its dynamic delegate. */
	class FFinishedProbe
	{
	public:
		FFinishedProbe()
			: Listener(NewObject<UNiagaraComponentLifecycleFinishProbe>(GetTransientPackage(), NAME_None, RF_Transient))
		{
		}

		~FFinishedProbe()
		{
			Listener->MarkAsGarbage();
		}

		void Arm(UNiagaraComponent* Component)
		{
			Listener->FinishCount = 0;
			Listener->bFinishedBeforeDestroy = true;
			Component->OnSystemFinished.AddUniqueDynamic(Listener.Get(), &UNiagaraComponentLifecycleFinishProbe::OnSystemFinished);
		}

		bool HasFired(UNiagaraComponent* Component) const
		{
			return Listener->FinishCount > 0;
		}

		int32 GetFinishCount() const
		{
			return Listener->FinishCount;
		}

		bool FinishedBeforeDestroy() const
		{
			return Listener->bFinishedBeforeDestroy;
		}

		void Disarm(UNiagaraComponent* Component)
		{
			Component->OnSystemFinished.RemoveDynamic(Listener.Get(), &UNiagaraComponentLifecycleFinishProbe::OnSystemFinished);
		}

	private:
		TStrongObjectPtr<UNiagaraComponentLifecycleFinishProbe> Listener;
	};

	/** A registered, inactive component that is neither pooled nor auto destroyed, and never culled by scalability (a test world has no views). */
	UNiagaraComponent* SpawnInactive(UWorld* World, UNiagaraSystem* System)
	{
		UNiagaraComponent* Component = UNiagaraFunctionLibrary::SpawnSystemAtLocation(World, System, FVector::ZeroVector, FRotator::ZeroRotator,
			FVector(1.0), /*bAutoDestroy*/ false, /*bAutoActivate*/ false, ENCPoolMethod::None, /*bPreCullCheck*/ false);
		if (Component)
		{
			Component->SetAllowScalability(false);
		}
		return Component;
	}

	/** Ticks until Predicate holds; returns the number of ticks taken, or INDEX_NONE if MaxTicks passed first. */
	template<typename PredicateType>
	int32 TickUntil(FNiagaraRuntimeTestWorld& TestWorld, PredicateType&& Predicate, int32 MaxTicks = MaxCompletionTicks)
	{
		for (int32 NumTicks = 0; NumTicks <= MaxTicks; ++NumTicks)
		{
			if (Predicate())
			{
				return NumTicks;
			}
			if (NumTicks == MaxTicks)
			{
				break;
			}
			TestWorld.Tick(TickStep, TickStep);
			FPlatformProcess::SleepNoStats(0.001f);
		}
		return INDEX_NONE;
	}

	bool ActivateReady(UNiagaraComponent* Component)
	{
		// Wait for PSOs without aging one-shot systems while other fixtures are still activating.
		Component->Activate(true);
		const double Deadline = FPlatformTime::Seconds() + 30.0;
		while (EnumHasAnyFlags(Component->GetSoloReasons(), ENiagaraSoloReason::AwaitingActivation) && FPlatformTime::Seconds() < Deadline)
		{
			FTaskGraphInterface::Get().ProcessThreadUntilIdle(ENamedThreads::GameThread);
			FlushRenderingCommands();
			FPlatformProcess::SleepNoStats(0.001f);
			Component->Activate(true);
		}
		return Component->IsActive() && !EnumHasAnyFlags(Component->GetSoloReasons(), ENiagaraSoloReason::AwaitingActivation);
	}

	/** Reads the private bAutoDestroy flag through reflection, as the spawn helpers set it but the component exposes no getter. */
	bool GetAutoDestroy(const UNiagaraComponent* Component)
	{
		const FBoolProperty* Property = FindFProperty<FBoolProperty>(UNiagaraComponent::StaticClass(), TEXT("bAutoDestroy"));
		return Property != nullptr && Property->GetPropertyValue_InContainer(Component);
	}

	FNiagaraSystemInstance* GetInstance(UNiagaraComponent* Component)
	{
		FNiagaraSystemInstanceControllerPtr Controller = Component ? Component->GetSystemInstanceController() : nullptr;
		return Controller.IsValid() ? Controller->GetSystemInstance_Unsafe() : nullptr;
	}

	/** Counts the components of System that the pool holds as free in World (pooled components are outered to the world settings). */
	int32 CountFreeInPool(UWorld* World, UNiagaraSystem* System)
	{
		int32 Count = 0;
		if (AWorldSettings* WorldSettings = World ? World->GetWorldSettings(false, false) : nullptr)
		{
			TArray<UNiagaraComponent*> Components;
			WorldSettings->GetComponents(Components);
			for (UNiagaraComponent* Component : Components)
			{
				if (IsValid(Component) && Component->GetAsset() == System && Component->PoolingMethod == ENCPoolMethod::FreeInPool)
				{
					++Count;
				}
			}
		}
		return Count;
	}

	/**
	 * Game world created without an FX system, so FNiagaraGpuComputeDispatchInterface::Get returns null and
	 * UNiagaraComponent::IsWorldReadyToRun() is false: the state a world is in before its scene has the GPU compute dispatch
	 * that system instances need. MakeReady() gives the world a new scene with an FX system, as UWorld::RecreateScene does.
	 */
	class FNotReadyTestWorld
	{
	public:
		FNotReadyTestWorld()
		{
			const UWorld::InitializationValues InitValues = UWorld::InitializationValues()
				.CreateFXSystem(false)
				.CreatePhysicsScene(true)
				.ShouldSimulatePhysics(false)
				.EnableTraceCollision(true)
				.CreateNavigation(false)
				.CreateAISystem(false);
			World = UWorld::CreateWorld(EWorldType::Game, false, MakeUniqueObjectName(GetTransientPackage(), UWorld::StaticClass(), TEXT("NiagaraNotReadyTestWorld")),
				nullptr, true, SP_NumPlatforms, &InitValues);
			if (World == nullptr)
			{
				return;
			}
			// Actor destruction during world cleanup looks the world up by context.
			if (GEngine)
			{
				GEngine->CreateNewWorldContext(EWorldType::Game).SetCurrentWorld(World);
				bHasWorldContext = true;
			}
			FURL URL;
			World->InitializeActorsForPlay(URL);
			World->BeginPlay();
		}

		~FNotReadyTestWorld()
		{
			if (World != nullptr)
			{
				World->DestroyWorld(false);
				if (bHasWorldContext && GEngine)
				{
					GEngine->DestroyWorldContext(World);
				}
			}
		}

		FNotReadyTestWorld(const FNotReadyTestWorld&) = delete;
		FNotReadyTestWorld& operator=(const FNotReadyTestWorld&) = delete;

		UWorld* GetWorld() const
		{
			return World;
		}

		void MakeReady()
		{
			// Scene extensions are created with their scene, so adding an FX system to the existing scene is not enough.
			TArray<FComponentRecreateRenderStateContext> RecreateRenderStateContexts;
			for (TObjectIterator<UActorComponent> It; It; ++It)
			{
				if (It->IsRegistered() && It->GetWorld() == World)
				{
					RecreateRenderStateContexts.Emplace(*It);
				}
			}

			FWorldDelegates::OnPreRecreateScene.Broadcast(World);
			for (ULevel* Level : World->GetLevels())
			{
				Level->ReleaseRenderingResources();
			}

			IRendererModule& RendererModule = GetRendererModule();
			// Detach the scene first: its teardown flags registered components that still resolve to it.
			FSceneInterface* OldScene = World->Scene;
			World->Scene = nullptr;
			OldScene->Release();
			RendererModule.AllocateScene(World, World->RequiresHitProxies(), true);
			World->UpdateParameterCollectionInstances(true, true);

			for (ULevel* Level : World->GetLevels())
			{
				Level->InitializeRenderingResources();
				Level->PrecomputedVisibilityHandler.UpdateScene(World->Scene);
				Level->PrecomputedVolumeDistanceField.UpdateScene(World->Scene);
			}
			FWorldDelegates::OnPostRecreateScene.Broadcast(World);
		}

		/**
		 * Ticks NumTicks engine subframes as FNiagaraRuntimeTestWorld::Tick does. The world's tick does
		 * not run component tick functions here, so each frame also ticks the given components the way the tick task manager
		 * would: only those whose tick is enabled.
		 */
		void Tick(int32 NumTicks, TConstArrayView<UNiagaraComponent*> Components)
		{
			const double SavedDeltaTime = FApp::GetDeltaTime();
			for (int32 TickIndex = 0; TickIndex < NumTicks; ++TickIndex)
			{
				UEngine::AdvanceEngineSubFrame(TickStep, false);
				World->Tick(LEVELTICK_All, TickStep);
				for (UNiagaraComponent* Component : Components)
				{
					if (IsValid(Component) && Component->IsComponentTickEnabled())
					{
						Component->TickComponent(TickStep, LEVELTICK_All, &Component->PrimaryComponentTick);
					}
				}
			}
			FAppTime::SetDeltaTime(SavedDeltaTime);
		}

	private:
		UWorld* World = nullptr;
		bool bHasWorldContext = false;
	};

	/** Every CPU execution store and GPU parameter store of the instance's emitters. */
	TArray<const FNiagaraParameterStore*> GetEmitterExecutionStores(FNiagaraSystemInstance& Instance)
	{
		TArray<const FNiagaraParameterStore*> Stores;
		for (const FNiagaraEmitterInstanceRef& Emitter : Instance.GetEmitters())
		{
			if (Emitter->IsDisabled())
			{
				continue;
			}
			if (FNiagaraComputeExecutionContext* GPUContext = Emitter->GetGPUContext())
			{
				Stores.Add(&GPUContext->CombinedParamStore);
			}
			else if (FNiagaraEmitterInstanceImpl* Stateful = Emitter->AsStateful())
			{
				Stores.Add(&Stateful->GetSpawnExecutionContext().Parameters);
				Stores.Add(&Stateful->GetUpdateExecutionContext().Parameters);
			}
		}
		return Stores;
	}
}

/**
 * Activation lifecycle of a Niagara component in a simulating game world, on the one-shot DirectionalBurst template.
 * Catches: an effect that never starts or never ends, a lost or repeated OnSystemFinished, a component that keeps ticking
 * after it completed, AutoDestroy that leaks the component, ResetSystem / ReinitializeSystem that do not restart or rebuild,
 * an editor property edit that starts an inactive component, spawn helpers that drop attachment, auto-activate, auto-destroy
 * or pooling method, a pooled component reclaimed while it is still playing, and user values that never reach the running
 * simulation. Simulation needs a renderer, hence NonNullRHI.
 */
BEGIN_DEFINE_SPEC(FNiagaraComponentLifecycleSpec, "Niagara.Runtime.Component.Lifecycle",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)
	// Held strongly because BeforeEach, It and AfterEach can run in different frames, with garbage collection in between.
	TStrongObjectPtr<UNiagaraSystem> Template;
END_DEFINE_SPEC(FNiagaraComponentLifecycleSpec)

void FNiagaraComponentLifecycleSpec::Define()
{
	using namespace NiagaraComponentLifecycleTestsLocal;

	BeforeEach([this]()
	{
		Template.Reset(LoadCompiledTemplateSystem(DirectionalBurstPath));
		TestTrue(TEXT("Fixture: the DirectionalBurst template loads, compiles and is ready to run"), Template.IsValid());
	});

	AfterEach([this]()
	{
		Template.Reset();
	});

	Describe("Activate and Deactivate", [this]()
	{
		It("starts an instance on Activate, lets it finish on Deactivate, then completes, stops ticking and broadcasts OnSystemFinished once", [this]()
		{
			if (!Template.IsValid())
			{
				return;
			}
			FNiagaraRuntimeTestWorld TestWorld(EWorldType::Game);
			UNiagaraComponent* Component = SpawnInactive(TestWorld.GetWorld(), Template.Get());
			if (!TestNotNull(TEXT("Fixture: the component is created"), Component) || !TestFalse(TEXT("Fixture: the component starts inactive"), Component->IsActive()))
			{
				return;
			}
			FFinishedProbe Probe;
			Probe.Arm(Component);

			if (!TestTrue(TEXT("Fixture: activation completes before sampling"), ActivateReady(Component)))
			{
				return;
			}
			if (!TestTrue(TEXT("Activate makes the component active once PSO precaching finishes"), TickUntil(TestWorld, [Component]() { FNiagaraSystemInstance* Instance = GetInstance(Component); return Component->IsActive() && Instance != nullptr && Instance->GetAge() > 0.0f; }) != INDEX_NONE))
			{
				return;
			}
			TestNotNull(TEXT("Activate creates a system instance"), GetInstance(Component));

			const float AgeBeforeActiveTicks = GetInstance(Component)->GetAge();
			TestWorld.Tick(3.0f * TickStep, TickStep);
			TestTrue(TEXT("A running burst stays active"), Component->IsActive());
			FNiagaraSystemInstance* RunningInstance = GetInstance(Component);
			TestTrue(TEXT("An active component's instance is ticked: its age advances"), RunningInstance != nullptr && RunningInstance->GetAge() > AgeBeforeActiveTicks);
			TestFalse(TEXT("OnSystemFinished is not broadcast while the system runs"), Probe.HasFired(Component));

			Component->Deactivate();
			TestTrue(TEXT("Deactivate lets live particles finish: the component is still active right after the call"), Component->IsActive());
			TestFalse(TEXT("Deactivate does not broadcast OnSystemFinished before the emitters finish"), Probe.HasFired(Component));

			const int32 NumTicks = TickUntil(TestWorld, [Component]() { return !Component->IsActive(); });
			if (!TestTrue(*FString::Printf(TEXT("A deactivated component completes within %d ticks"), MaxCompletionTicks), NumTicks != INDEX_NONE))
			{
				return;
			}
			TestEqual(TEXT("Completion broadcasts OnSystemFinished exactly once"), Probe.GetFinishCount(), 1);
			TestTrue(TEXT("A completed component reports IsComplete"), Component->IsComplete());
			FNiagaraSystemInstance* CompletedInstance = GetInstance(Component);
			const float AgeAtCompletion = CompletedInstance ? CompletedInstance->GetAge() : -1.0f;

			// Further deactivation and ticks after completion must not report a second finish or tick the instance again.
			Probe.Arm(Component);
			Component->Deactivate();
			Component->DeactivateImmediate();
			TestWorld.Tick(10.0f * TickStep, TickStep);
			TestFalse(TEXT("OnSystemFinished is broadcast only once per activation"), Probe.HasFired(Component));
			CompletedInstance = GetInstance(Component);
			// A missing instance cannot show whether ticking stopped, so it must not satisfy the check below.
			if (TestNotNull(TEXT("A completed component keeps its system instance, so its age can be checked"), CompletedInstance))
			{
				TestTrue(TEXT("A completed component stops ticking: its instance does not age"), CompletedInstance->GetAge() == AgeAtCompletion);
			}
			TestFalse(TEXT("A completed component stays inactive"), Component->IsActive());
			Probe.Disarm(Component);

			TestWorld.Destroy(false);
		});

		It("completes in the same call on DeactivateImmediate, broadcasts OnSystemFinished and stops ticking", [this]()
		{
			if (!Template.IsValid())
			{
				return;
			}
			FNiagaraRuntimeTestWorld TestWorld(EWorldType::Game);
			UNiagaraComponent* Component = SpawnInactive(TestWorld.GetWorld(), Template.Get());
			if (!TestNotNull(TEXT("Fixture: the component is created"), Component))
			{
				return;
			}
			if (!TestTrue(TEXT("Fixture: activation completes before sampling"), ActivateReady(Component)))
			{
				return;
			}
			const float AgeBeforeActiveTicks = GetInstance(Component)->GetAge();
			TestWorld.Tick(3.0f * TickStep, TickStep);
			if (!TestTrue(TEXT("Fixture: the burst is running"), Component->IsActive()))
			{
				return;
			}
			FFinishedProbe Probe;
			Probe.Arm(Component);

			Component->DeactivateImmediate();
			TestFalse(TEXT("DeactivateImmediate makes the component inactive in the same call"), Component->IsActive());
			TestTrue(TEXT("DeactivateImmediate completes the component in the same call"), Component->IsComplete());
			TestEqual(TEXT("DeactivateImmediate broadcasts OnSystemFinished once in the same call"), Probe.GetFinishCount(), 1);
			FNiagaraSystemInstance* Instance = GetInstance(Component);
			const float AgeAtCompletion = Instance ? Instance->GetAge() : -1.0f;
			TestWorld.Tick(5.0f * TickStep, TickStep);
			TestEqual(TEXT("Later ticks do not repeat the completion broadcast"), Probe.GetFinishCount(), 1);
			Instance = GetInstance(Component);
			// A missing instance cannot show whether ticking stopped, so it must not satisfy the check below.
			if (TestNotNull(TEXT("A component completed by DeactivateImmediate keeps its system instance, so its age can be checked"), Instance))
			{
				TestTrue(TEXT("A component completed by DeactivateImmediate stops ticking: its instance does not age"), Instance->GetAge() == AgeAtCompletion);
			}
			Probe.Disarm(Component);

			TestWorld.Destroy(false);
		});
	});

	Describe("AutoDestroy", [this]()
	{
		It("destroys the component once the system completes on its own", [this]()
		{
			if (!Template.IsValid())
			{
				return;
			}
			FNiagaraRuntimeTestWorld TestWorld(EWorldType::Game);
			UNiagaraComponent* Component = UNiagaraFunctionLibrary::SpawnSystemAtLocation(TestWorld.GetWorld(), Template.Get(), FVector::ZeroVector,
				FRotator::ZeroRotator, FVector(1.0), /*bAutoDestroy*/ true, /*bAutoActivate*/ false, ENCPoolMethod::None, /*bPreCullCheck*/ false);
			if (!TestNotNull(TEXT("Fixture: the component is created"), Component))
			{
				return;
			}
			Component->SetAllowScalability(false);
			if (!TestTrue(TEXT("Fixture: activation completes before sampling"), ActivateReady(Component)))
			{
				return;
			}
			if (!TestTrue(TEXT("Fixture: the component becomes active"), TickUntil(TestWorld, [Component]() { return Component->IsActive(); }) != INDEX_NONE))
			{
				return;
			}

			FFinishedProbe Probe;
			Probe.Arm(Component);
			TWeakObjectPtr<UNiagaraComponent> WeakComponent = Component;
			const int32 NumTicks = TickUntil(TestWorld, [&WeakComponent]() { return !WeakComponent.IsValid() || !WeakComponent->IsActive(); });
			if (!TestTrue(*FString::Printf(TEXT("The one-shot burst completes within %d ticks"), MaxCompletionTicks), NumTicks != INDEX_NONE))
			{
				return;
			}
			TestEqual(TEXT("System completion is broadcast once"), Probe.GetFinishCount(), 1);
			TestTrue(TEXT("System completion is broadcast before AutoDestroy"), Probe.FinishedBeforeDestroy());
			TestTrue(TEXT("An AutoDestroy component is destroyed when its system completes"), !WeakComponent.IsValid() || WeakComponent->IsBeingDestroyed());

			TestWorld.Destroy(false);
		});
	});

	Describe("ResetSystem and ReinitializeSystem", [this]()
	{
		It("restarts the same instance at age 0 on ResetSystem and replaces the instance on ReinitializeSystem", [this]()
		{
			if (!Template.IsValid())
			{
				return;
			}
			FNiagaraRuntimeTestWorld TestWorld(EWorldType::Game);
			UNiagaraComponent* Component = SpawnInactive(TestWorld.GetWorld(), Template.Get());
			if (!TestNotNull(TEXT("Fixture: the component is created"), Component))
			{
				return;
			}
			if (!TestTrue(TEXT("Fixture: activation completes before sampling"), ActivateReady(Component)))
			{
				return;
			}
			TestWorld.Tick(6.0f * TickStep, TickStep);
			FNiagaraSystemInstance* Instance = GetInstance(Component);
			if (Instance == nullptr)
			{
				AddError(TEXT("Fixture: the active component has no instance"));
				return;
			}
			if (!TestTrue(TEXT("Fixture: the instance has aged"), Instance->GetAge() > 0.0f))
			{
				return;
			}
			const FNiagaraSystemInstanceID IdBeforeReset = Instance->GetId();

			Component->ResetSystem();
			Instance = GetInstance(Component);
			TestTrue(TEXT("ResetSystem keeps the component active"), Component->IsActive());
			TestTrue(TEXT("ResetSystem restarts the same system instance"), Instance != nullptr && Instance->GetId() == IdBeforeReset);
			TestTrue(TEXT("ResetSystem restarts the instance at age 0"), Instance != nullptr && FMath::IsNearlyZero(Instance->GetAge()));

			TestWorld.Tick(6.0f * TickStep, TickStep);
			Instance = GetInstance(Component);
			if (Instance == nullptr)
			{
				AddError(TEXT("Fixture: the reset component has no instance"));
				return;
			}
			if (!TestTrue(TEXT("Fixture: the reset instance has aged again"), Instance->GetAge() > 0.0f))
			{
				return;
			}
			const FNiagaraSystemInstanceID IdBeforeReinit = Instance->GetId();

			Component->ReinitializeSystem();
			Instance = GetInstance(Component);
			TestTrue(TEXT("ReinitializeSystem keeps the component active"), Component->IsActive());
			TestTrue(TEXT("ReinitializeSystem replaces the system instance"), Instance != nullptr && Instance->GetId() != IdBeforeReinit);
			TestTrue(TEXT("ReinitializeSystem starts the new instance at age 0"), Instance != nullptr && FMath::IsNearlyZero(Instance->GetAge()));

			TestWorld.Destroy(false);
		});
	});

	Describe("Reactivation with tick passes", [this]()
	{
		// Catches: completion releasing the simulation so every activation rebuilds the emitters, and a reused instance that
		// keeps emitters a reinit replaced while it was inactive.
		It("reuses the emitters of a completed instance on Activate, and rebuilds them after a reinit while inactive", [this]()
		{
			if (!Template.IsValid())
			{
				return;
			}
			FNiagaraScopedConsoleVariable UseTickPasses(TEXT("fx.Niagara.WorldManager.UseTickPasses"), TEXT("1"));
			FNiagaraRuntimeTestWorld TestWorld(EWorldType::Game);
			const FNiagaraWorldManager* WorldManager = TestWorld.GetWorldManager();
			if (!TestTrue(TEXT("Fixture: the world manager uses tick passes"), WorldManager != nullptr && WorldManager->UseTickPasses()))
			{
				return;
			}

			for (const bool bForceSolo : { false, true })
			{
				const TCHAR* const ModeName = bForceSolo ? TEXT("Solo") : TEXT("Shared");
				UNiagaraComponent* Component = SpawnInactive(TestWorld.GetWorld(), Template.Get());
				if (!TestNotNull(TEXT("Fixture: the component is created"), Component))
				{
					return;
				}
				Component->SetForceSolo(bForceSolo);
				if (!TestTrue(TEXT("Fixture: activation completes before sampling"), ActivateReady(Component)))
				{
					return;
				}
				if (!TestTrue(TEXT("Fixture: the burst completes"), TickUntil(TestWorld, [Component]() { return Component->IsComplete(); }) != INDEX_NONE))
				{
					return;
				}
				FNiagaraSystemInstance* Instance = GetInstance(Component);
				if (Instance == nullptr || Instance->GetEmitters().Num() == 0)
				{
					AddError(TEXT("Fixture: the completed instance has emitters"));
					return;
				}
				if (!TestEqual(*FString::Printf(TEXT("Fixture: %s instance runs in the requested mode"), ModeName), Instance->IsSolo(), bForceSolo))
				{
					return;
				}
				const FNiagaraSystemInstanceID IdBeforeActivate = Instance->GetId();
				const TWeakPtr<FNiagaraEmitterInstance, ESPMode::ThreadSafe> EmitterBeforeActivate = Instance->GetEmitters()[0];

				Component->Activate(true);
				Instance = GetInstance(Component);
				TestTrue(*FString::Printf(TEXT("%s: reactivating keeps the system instance"), ModeName), Instance != nullptr && Instance->GetId() == IdBeforeActivate);
				TestTrue(*FString::Printf(TEXT("%s: reactivating a completed instance reuses its emitters"), ModeName), Instance != nullptr && Instance->GetEmitters().Num() > 0 && EmitterBeforeActivate.Pin().Get() == &Instance->GetEmitters()[0].Get());
				TestTrue(*FString::Printf(TEXT("%s: the reactivated instance runs"), ModeName), Component->IsActive() && Instance != nullptr && !Instance->IsComplete() && Instance->GetSystemSimulation().IsValid());
				if (!TestTrue(*FString::Printf(TEXT("%s: the reactivated burst completes again"), ModeName), TickUntil(TestWorld, [Component]() { return Component->IsComplete(); }) != INDEX_NONE))
				{
					return;
				}

				Instance = GetInstance(Component);
				if (Instance == nullptr || Instance->GetEmitters().Num() == 0)
				{
					AddError(TEXT("Fixture: the completed instance still has emitters"));
					return;
				}
				const TWeakPtr<FNiagaraEmitterInstance, ESPMode::ThreadSafe> EmitterBeforeReinit = Instance->GetEmitters()[0];
				{
					FNiagaraSystemUpdateContext UpdateContext;
					UpdateContext.AddComponents(/*bReInit*/ true, [Component](UNiagaraComponent* Candidate) { return Candidate == Component; });
				}

				Component->Activate(true);
				Instance = GetInstance(Component);
				TestTrue(*FString::Printf(TEXT("%s: activating after a reinit rebuilds the emitters"), ModeName), Instance != nullptr && Instance->GetEmitters().Num() > 0 && EmitterBeforeReinit.Pin().Get() != &Instance->GetEmitters()[0].Get());
				TestTrue(*FString::Printf(TEXT("%s: the rebuilt instance runs"), ModeName), Component->IsActive() && Instance != nullptr && !Instance->IsComplete());
				TestTrue(*FString::Printf(TEXT("%s: the rebuilt instance ages"), ModeName), TickUntil(TestWorld, [Component]() { FNiagaraSystemInstance* RebuiltInstance = GetInstance(Component); return RebuiltInstance != nullptr && RebuiltInstance->GetAge() > 0.0f; }) != INDEX_NONE);

				Component->DeactivateImmediate();
			}

			TestWorld.Destroy(false);
		});
	});

#if WITH_EDITOR
	Describe("PostEditChangeProperty", [this]()
	{
		It("leaves an inactive component that does not auto activate inactive, and keeps an active one running", [this]()
		{
			if (!Template.IsValid())
			{
				return;
			}
			FNiagaraRuntimeTestWorld TestWorld(EWorldType::Game);
			UNiagaraComponent* Inactive = SpawnInactive(TestWorld.GetWorld(), Template.Get());
			UNiagaraComponent* Active = SpawnInactive(TestWorld.GetWorld(), Template.Get());
			if (!TestNotNull(TEXT("Fixture: the inactive component is created"), Inactive) || !TestNotNull(TEXT("Fixture: the active component is created"), Active))
			{
				return;
			}
			if (!TestTrue(TEXT("Fixture: activation completes before the active property edit"), ActivateReady(Active)))
			{
				return;
			}
			if (!TestFalse(TEXT("Fixture: the component does not auto activate"), Inactive->bAutoActivate) || !TestFalse(TEXT("Fixture: the component is inactive"), Inactive->IsActive()))
			{
				return;
			}

			// An event without a property is the generic "something changed" edit, which takes the reinitialise path.
			FPropertyChangedEvent Edit(nullptr);
			Inactive->PostEditChangeProperty(Edit);
			Active->PostEditChangeProperty(Edit);

			TestFalse(TEXT("A property edit does not activate an inactive component"), Inactive->IsActive());
			TestTrue(TEXT("A property edit keeps an active component active"), Active->IsActive());

			TestWorld.Destroy(false);
		});
	});
#endif

	Describe("Spawn helpers", [this]()
	{
		It("SpawnSystemAtLocation passes transform, auto-activate, auto-destroy and pooling method through", [this]()
		{
			if (!Template.IsValid())
			{
				return;
			}
			FNiagaraScopedConsoleVariable PoolEnable(TEXT("FX.NiagaraComponentPool.Enable"), TEXT("1"));
			FNiagaraRuntimeTestWorld TestWorld(EWorldType::Game);
			const FVector Location(100.0, -200.0, 300.0);

			UNiagaraComponent* Started = UNiagaraFunctionLibrary::SpawnSystemAtLocation(TestWorld.GetWorld(), Template.Get(), Location, FRotator::ZeroRotator,
				FVector(2.0), /*bAutoDestroy*/ true, /*bAutoActivate*/ true, ENCPoolMethod::None, /*bPreCullCheck*/ false);
			if (TestNotNull(TEXT("SpawnSystemAtLocation creates a component"), Started))
			{
				TestTrue(TEXT("bAutoActivate=true requests activation before the readiness wait"), Started->IsActive() || EnumHasAnyFlags(Started->GetSoloReasons(), ENiagaraSoloReason::AwaitingActivation));
				TestTrue(TEXT("Requested activation completes after readiness"), ActivateReady(Started));
				TestTrue(TEXT("bAutoDestroy=true reaches the component"), GetAutoDestroy(Started));
				TestTrue(TEXT("PoolingMethod None reaches the component"), Started->PoolingMethod == ENCPoolMethod::None);
				TestEqual(TEXT("The component is placed at the requested location"), Started->GetComponentLocation(), Location);
				TestEqual(TEXT("The component has the requested scale"), Started->GetComponentScale(), FVector(2.0));
			}

			UNiagaraComponent* Held = UNiagaraFunctionLibrary::SpawnSystemAtLocation(TestWorld.GetWorld(), Template.Get(), Location, FRotator::ZeroRotator,
				FVector(1.0), /*bAutoDestroy*/ false, /*bAutoActivate*/ false, ENCPoolMethod::ManualRelease, /*bPreCullCheck*/ false);
			if (TestNotNull(TEXT("SpawnSystemAtLocation creates a pooled component"), Held))
			{
				TestFalse(TEXT("bAutoActivate=false spawns an inactive component"), Held->IsActive());
				TestFalse(TEXT("bAutoDestroy=false reaches the component"), GetAutoDestroy(Held));
				TestTrue(TEXT("PoolingMethod ManualRelease reaches the component"), Held->PoolingMethod == ENCPoolMethod::ManualRelease);
			}

			TestWorld.Destroy(false);
		});

		It("SpawnSystemAttached attaches to the parent and passes relative location, auto-activate, auto-destroy and pooling method through", [this]()
		{
			if (!Template.IsValid())
			{
				return;
			}
			FNiagaraScopedConsoleVariable PoolEnable(TEXT("FX.NiagaraComponentPool.Enable"), TEXT("1"));
			FNiagaraRuntimeTestWorld TestWorld(EWorldType::Game);
			AActor* Parent = TestWorld.GetWorld()->SpawnActor<AActor>();
			if (!TestNotNull(TEXT("Fixture: the parent actor is spawned"), Parent))
			{
				return;
			}
			USceneComponent* Root = NewObject<USceneComponent>(Parent, TEXT("Root"));
			Parent->SetRootComponent(Root);
			Root->RegisterComponent();
			Root->SetWorldLocation(FVector(10.0, 0.0, 0.0));
			const FVector RelativeLocation(0.0, 0.0, 50.0);

			UNiagaraComponent* Started = UNiagaraFunctionLibrary::SpawnSystemAttached(Template.Get(), Root, NAME_None, RelativeLocation, FRotator::ZeroRotator,
				EAttachLocation::KeepRelativeOffset, /*bAutoDestroy*/ true, /*bAutoActivate*/ true, ENCPoolMethod::None, /*bPreCullCheck*/ false);
			if (TestNotNull(TEXT("SpawnSystemAttached creates a component"), Started))
			{
				TestTrue(TEXT("The component is attached to the requested parent"), Started->GetAttachParent() == Root);
				TestEqual(TEXT("The component keeps the requested relative location"), Started->GetRelativeLocation(), RelativeLocation);
				TestEqual(TEXT("The component follows its parent in world space"), Started->GetComponentLocation(), FVector(10.0, 0.0, 50.0));
				TestTrue(TEXT("bAutoActivate=true requests activation before the readiness wait"), Started->IsActive() || EnumHasAnyFlags(Started->GetSoloReasons(), ENiagaraSoloReason::AwaitingActivation));
				TestTrue(TEXT("Requested activation completes after readiness"), ActivateReady(Started));
				TestTrue(TEXT("bAutoDestroy=true reaches the component"), GetAutoDestroy(Started));
				TestTrue(TEXT("PoolingMethod None reaches the component"), Started->PoolingMethod == ENCPoolMethod::None);
			}

			UNiagaraComponent* Held = UNiagaraFunctionLibrary::SpawnSystemAttached(Template.Get(), Root, NAME_None, RelativeLocation, FRotator::ZeroRotator,
				EAttachLocation::KeepRelativeOffset, /*bAutoDestroy*/ false, /*bAutoActivate*/ false, ENCPoolMethod::ManualRelease, /*bPreCullCheck*/ false);
			if (TestNotNull(TEXT("SpawnSystemAttached creates a pooled component"), Held))
			{
				TestTrue(TEXT("A pooled attached component is attached to the requested parent"), Held->GetAttachParent() == Root);
				TestFalse(TEXT("bAutoActivate=false spawns an inactive component"), Held->IsActive());
				TestFalse(TEXT("bAutoDestroy=false reaches the component"), GetAutoDestroy(Held));
				TestTrue(TEXT("PoolingMethod ManualRelease reaches the component"), Held->PoolingMethod == ENCPoolMethod::ManualRelease);
			}

			TestWorld.Destroy(false);
		});
	});

	Describe("ReleaseToPool", [this]()
	{
		It("on an active ManualRelease component defers reclaim until the system completes", [this]()
		{
			if (!Template.IsValid())
			{
				return;
			}
			FNiagaraScopedConsoleVariable PoolEnable(TEXT("FX.NiagaraComponentPool.Enable"), TEXT("1"));
			// Plugin content is shared with the editor: the pool size is restored below.
			const uint32 SavedMaxPoolSize = Template->MaxPoolSize;
			const uint32 SavedPoolPrimeSize = Template->PoolPrimeSize;
			Template->MaxPoolSize = 2;
			Template->PoolPrimeSize = 0;
			ON_SCOPE_EXIT { Template->MaxPoolSize = SavedMaxPoolSize; Template->PoolPrimeSize = SavedPoolPrimeSize; };

			FNiagaraRuntimeTestWorld TestWorld(EWorldType::Game);
			// The spawn helper takes the component from the world's pool and registers it, as gameplay code gets it.
			UNiagaraComponent* Component = UNiagaraFunctionLibrary::SpawnSystemAtLocation(TestWorld.GetWorld(), Template.Get(), FVector::ZeroVector,
				FRotator::ZeroRotator, FVector(1.0), /*bAutoDestroy*/ false, /*bAutoActivate*/ false, ENCPoolMethod::ManualRelease, /*bPreCullCheck*/ false);
			if (Component == nullptr)
			{
				AddError(TEXT("Fixture: the pool hands out a component"));
				return;
			}
			if (!TestTrue(TEXT("Fixture: the pool hands out a ManualRelease component"), Component->PoolingMethod == ENCPoolMethod::ManualRelease))
			{
				return;
			}
			Component->SetAllowScalability(false);
			if (!TestTrue(TEXT("Fixture: activation completes before sampling"), ActivateReady(Component)))
			{
				return;
			}
			const float AgeBeforeActiveTicks = GetInstance(Component)->GetAge();
			TestWorld.Tick(3.0f * TickStep, TickStep);
			if (!TestTrue(TEXT("Fixture: the pooled component is playing"), Component->IsActive()))
			{
				return;
			}

			Component->ReleaseToPool();
			TestTrue(TEXT("Releasing an active component does not return it to the pool yet"), Component->PoolingMethod == ENCPoolMethod::ManualRelease_OnComplete);
			TestEqual(TEXT("The pool holds no free component while the released one still plays"), CountFreeInPool(TestWorld.GetWorld(), Template.Get()), 0);
			TestTrue(TEXT("The released component keeps playing until it finishes"), IsValid(Component) && Component->IsActive());

			const int32 NumTicks = TickUntil(TestWorld, [Component]() { return !IsValid(Component) || !Component->IsActive(); });
			if (!TestTrue(*FString::Printf(TEXT("The released component completes within %d ticks"), MaxCompletionTicks), NumTicks != INDEX_NONE))
			{
				return;
			}
			TestTrue(TEXT("On completion the released component is reclaimed by the pool"), IsValid(Component) && Component->PoolingMethod == ENCPoolMethod::FreeInPool);
			TestEqual(TEXT("On completion the pool holds the released component as free"), CountFreeInPool(TestWorld.GetWorld(), Template.Get()), 1);

			TestWorld.Destroy(false);
		});
	});

	Describe("System fixed bounds", [this]()
	{
		It("make the bounds the transformed box, survive re-activation and reinitialisation, and stop applying once cleared", [this]()
		{
			if (!Template.IsValid())
			{
				return;
			}
			FNiagaraRuntimeTestWorld TestWorld(EWorldType::Game);
			UNiagaraComponent* Component = SpawnInactive(TestWorld.GetWorld(), Template.Get());
			if (!TestNotNull(TEXT("Fixture: the component is created"), Component))
			{
				return;
			}
			Component->SetWorldLocation(FVector(100.0, 200.0, 300.0));
			if (!TestTrue(TEXT("Fixture: activation completes before sampling"), ActivateReady(Component)))
			{
				return;
			}
			TestWorld.Tick(2.0f * TickStep, TickStep);

			// The component adopts bounds that grow at once but shrinks them only on a timer, so the box is larger than any
			// dynamic bounds of the burst. Expected value: half size (5000, 4000, 3000) about the local origin, moved to the
			// component's location.
			const FBox LocalBox(FVector(-5000.0, -4000.0, -3000.0), FVector(5000.0, 4000.0, 3000.0));
			auto InstanceUsesFixedBox = [Component, &LocalBox]()
			{
				FNiagaraSystemInstanceControllerPtr Controller = Component->GetSystemInstanceController();
				FNiagaraSystemInstance* Instance = Controller.IsValid() ? Controller->GetSystemInstance_Unsafe() : nullptr;
				if (Instance != nullptr)
				{
					Instance->WaitForConcurrentTickAndFinalize();
				}
				return Controller.IsValid() && Controller->IsValid() && Controller->GetLocalBounds().Equals(LocalBox, 1.0e-3);
			};

			Component->SetSystemFixedBounds(LocalBox);
			TestWorld.Tick(2.0f * TickStep, TickStep);
			const FBoxSphereBounds Bounds = Component->CalcBounds(Component->GetComponentTransform());
			TestEqual(TEXT("SetSystemFixedBounds centres the component bounds on the transformed box"), Bounds.Origin, FVector(100.0, 200.0, 300.0), 1.0e-3f);
			TestEqual(TEXT("SetSystemFixedBounds gives the component bounds the box's extent"), Bounds.BoxExtent, FVector(5000.0, 4000.0, 3000.0), 1.0e-3f);
			TestTrue(TEXT("SetSystemFixedBounds makes the instance's local bounds the box"), InstanceUsesFixedBox());

			Component->DeactivateImmediate();
			if (!TestTrue(TEXT("Fixture: activation completes before sampling"), ActivateReady(Component)))
			{
				return;
			}
			TestWorld.Tick(2.0f * TickStep, TickStep);
			TestTrue(TEXT("Fixed bounds still apply after the component is re-activated"), Component->IsActive() && InstanceUsesFixedBox());

			Component->ReinitializeSystem();
			TestWorld.Tick(2.0f * TickStep, TickStep);
			TestTrue(TEXT("Fixed bounds apply to the new instance after ReinitializeSystem"), Component->IsActive() && InstanceUsesFixedBox());

			Component->ClearSystemFixedBounds();
			TestWorld.Tick(2.0f * TickStep, TickStep);
			const FNiagaraSystemInstanceControllerPtr Controller = Component->GetSystemInstanceController();
			FNiagaraSystemInstance* Instance = Controller.IsValid() ? Controller->GetSystemInstance_Unsafe() : nullptr;
			if (Instance != nullptr)
			{
				Instance->WaitForConcurrentTickAndFinalize();
			}
			if (TestTrue(TEXT("Clearing fixed bounds retains a valid instance and local bounds"), Controller.IsValid() && Controller->IsValid() && Controller->GetLocalBounds().IsValid))
			{
				TestFalse(TEXT("ClearSystemFixedBounds returns the instance to bounds that are not the fixed box"), InstanceUsesFixedBox());
			}

			TestWorld.Destroy(false);
		});
	});

	Describe("User parameters on a running instance", [this]()
	{
		It("a float set on an active component reaches the emitter execution stores on the next tick", [this]()
		{
			TStrongObjectPtr<UNiagaraSystem> System(LoadCompiledTemplateSystem(UserParameterSystemPath));
			if (!TestTrue(TEXT("Fixture: the VectorFieldVisualizationSystem loads, compiles and is ready to run"), System.IsValid()))
			{
				return;
			}
			FNiagaraRuntimeTestWorld TestWorld(EWorldType::Game);
			UNiagaraComponent* Component = SpawnInactive(TestWorld.GetWorld(), System.Get());
			if (!TestNotNull(TEXT("Fixture: the component is created"), Component))
			{
				return;
			}
			if (!TestTrue(TEXT("Fixture: activation completes before sampling"), ActivateReady(Component)))
			{
				return;
			}
			TestWorld.Tick(2.0f * TickStep, TickStep);
			FNiagaraSystemInstance* Instance = GetInstance(Component);
			if (!TestNotNull(TEXT("Fixture: the active component has an instance"), Instance))
			{
				return;
			}

			Instance->WaitForConcurrentTickAndFinalize();

			// Pick a float user parameter that some emitter script reads; its value then lives in that emitter's execution store.
			const TArray<const FNiagaraParameterStore*> Stores = GetEmitterExecutionStores(*Instance);
			FNiagaraVariable UserFloat;
			const FNiagaraParameterStore* TargetStore = nullptr;
			for (const FNiagaraVariableWithOffset& Variable : Component->GetOverrideParameters().ReadParameterVariables())
			{
				if (Variable.GetType() != FNiagaraTypeDefinition::GetFloatDef())
				{
					continue;
				}
				for (const FNiagaraParameterStore* Store : Stores)
				{
					if (Store->FindParameterOffset(Variable) != nullptr)
					{
						UserFloat = FNiagaraVariable(Variable);
						TargetStore = Store;
						break;
					}
				}
				if (TargetStore)
				{
					break;
				}
			}
			if (!TestNotNull(TEXT("Fixture: an emitter execution store reads a float user parameter"), TargetStore))
			{
				return;
			}

			const float OldValue = TargetStore->GetParameterValue<float>(UserFloat);
			const float NewValue = OldValue + 7.25f;
			Component->SetVariableFloat(UserFloat.GetName(), NewValue);

			TestWorld.Tick(TickStep, TickStep);
			Instance->WaitForConcurrentTickAndFinalize();
			TestEqual(*FString::Printf(TEXT("%s set on the active component reaches the emitter execution store on the next tick"), *UserFloat.GetName().ToString()),
				TargetStore->GetParameterValue<float>(UserFloat), NewValue);

			TestWorld.Destroy(false);
		});
	});

	Describe("Activation while the world is not ready to run", [this]()
	{
		// Catches: a component deactivated while it waits to activate that keeps waiting, keeps its tick, or starts anyway once
		// the world (GPU compute dispatch, PSOs) becomes ready, which plays an effect the caller already stopped.
		It("waits on Activate; Deactivate ends the wait, and the component neither ticks nor activates once the world is ready", [this]()
		{
			if (!Template.IsValid())
			{
				return;
			}
			FNiagaraScopedConsoleVariable DisableTickOnDeactivate(TEXT("fx.Niagara.Rollback.DisableTickOnDeactivateWhileAwaiting"), TEXT("1"));
			if (!TestTrue(TEXT("Fixture: waiting deactivation disables ticking"), DisableTickOnDeactivate.IsValid()))
			{
				return;
			}
			FNotReadyTestWorld TestWorld;
			if (!TestNotNull(TEXT("Fixture: the world without an FX system is created"), TestWorld.GetWorld()))
			{
				return;
			}
			UNiagaraComponent* Stopped = SpawnInactive(TestWorld.GetWorld(), Template.Get());
			UNiagaraComponent* Waiting = SpawnInactive(TestWorld.GetWorld(), Template.Get());
			if (!TestNotNull(TEXT("Fixture: the component to deactivate is created"), Stopped) || !TestNotNull(TEXT("Fixture: the control component is created"), Waiting))
			{
				return;
			}
			if (!TestFalse(TEXT("Fixture: a world without an FX system is not ready to run"), Stopped->IsWorldReadyToRun()))
			{
				return;
			}

			UNiagaraComponent* const Components[] = { Stopped, Waiting };
			Stopped->Activate();
			Waiting->Activate();
			TestWorld.Tick(3, Components);
			TestFalse(TEXT("Activate in a world that is not ready does not activate the component"), Stopped->IsActive());
			TestFalse(TEXT("Activate in a world that is not ready creates no system instance"), Stopped->GetSystemInstanceController().IsValid());
			TestTrue(TEXT("A component waiting for the world keeps its tick enabled so it can retry"), Stopped->IsComponentTickEnabled());
			TestTrue(TEXT("A component waiting for the world counts as active for update contexts"), Stopped->IsActiveForUpdateContext());

			Stopped->Deactivate();
			TestFalse(TEXT("Deactivate while waiting disables the component tick"), Stopped->IsComponentTickEnabled());
			TestFalse(TEXT("Deactivate while waiting ends the wait: the component no longer counts as active for update contexts"), Stopped->IsActiveForUpdateContext());
			TestFalse(TEXT("Deactivate while waiting leaves the component inactive"), Stopped->IsActive());

			TestWorld.MakeReady();
			if (!TestTrue(TEXT("Fixture: the world is ready to run once it has an FX system"), Stopped->IsWorldReadyToRun()))
			{
				return;
			}

			// The control shows the wait does end when the world becomes ready, so the deactivated component staying inactive
			// below is caused by Deactivate and not by a world that never becomes ready.
			int32 NumTicks = 0;
			for (; NumTicks < MaxCompletionTicks && !Waiting->IsActive(); ++NumTicks)
			{
				FTaskGraphInterface::Get().ProcessThreadUntilIdle(ENamedThreads::GameThread);
				FlushRenderingCommands();
				FPlatformProcess::Sleep(0.001f);
				TestWorld.Tick(1, Components);
			}
			TestTrue(*FString::Printf(TEXT("Fixture: a component still waiting activates within %d ticks of the world becoming ready"), MaxCompletionTicks), Waiting->IsActive());

			TestFalse(TEXT("A component deactivated while waiting does not activate when the world becomes ready"), Stopped->IsActive());
			TestFalse(TEXT("A component deactivated while waiting creates no system instance when the world becomes ready"), Stopped->GetSystemInstanceController().IsValid());
			TestFalse(TEXT("A component deactivated while waiting does not re-enable its tick when the world becomes ready"), Stopped->IsComponentTickEnabled());

			// Code outside the component can enable its tick again (the replay net driver does); a component that no longer
			// waits must then not finish the activation it was waiting for.
			Stopped->SetComponentTickEnabled(true);
			TestWorld.Tick(3, Components);
			TestFalse(TEXT("A component deactivated while waiting does not activate when its tick runs after the world is ready"), Stopped->IsActive());
		});
	});
}

#endif // WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR
