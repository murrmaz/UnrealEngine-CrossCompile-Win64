// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Chaos/PhysicsResimulationManager.h"

#include "ChaosVisualDebugger/ChaosVisualDebuggerTrace.h"
#include "Chaos/Framework/PhysicsSolverBase.h"
#include "Chaos/PBDRigidsEvolutionGBF.h"
#include "Chaos/PhysicsObjectInternalInterface.h"
#include "Chaos/SimCallbackObject.h"
#include "Chaos/ResimConsoleVariables.h"
#include "Misc/ScopeExit.h"
#include "PBDRigidsSolver.h"
#include "RewindData.h"
#include "UObject/UObjectBaseUtility.h"

namespace Chaos
{
	static bool bSuppressRecordedWritesForRepushedProxies = true;
	static FAutoConsoleVariableRef CVarSuppressRecordedWritesForRepushedProxies(TEXT("p.Resim.SuppressRecordedWritesForRepushedProxies"), bSuppressRecordedWritesForRepushedProxies,
		TEXT("Externally driven resim only. When a resimulated step re-pushes a proxy from the game thread, drop that proxy's recorded writes for the step so the resim is its only source of state.\n")
		TEXT("0 restores the old behaviour, where the recorded pass's transform and velocity are applied first and survive wherever the resim dirtied fewer properties."));

	static bool bSkipStepNonResimParticlesOnCoalescedFrames = false;
	static FAutoConsoleVariableRef CVarSkipStepNonResimParticlesOnCoalescedFrames(TEXT("p.Resim.SkipStepNonResimParticlesOnCoalescedFrames"), bSkipStepNonResimParticlesOnCoalescedFrames,
		TEXT("When resim frames are coalesced, update the follower particles only for the target frame of the group instead of for every skipped frame.\n")
		TEXT("The follower state is absolute and the target frame overwrites it before the solver steps. Disable/enable or object state transitions that start and end inside a coalesced group are not replayed.\n")
		TEXT("A skipped frame whose push data has SimCommands for that frame still updates the followers, so the commands see the follower state of that frame. Has no effect without p.Resim.RewindDataOptimization."));

#if !UE_BUILD_SHIPPING || ENABLE_PGO_PROFILE
	static bool bDebugSimulateCorrections = false;
	static FAutoConsoleVariableRef CVarDebugSimulateCorrections(TEXT("p.Resim.Debug.SimulateCorrections"), bDebugSimulateCorrections,
		TEXT("Forces resimulations as if server corrections were arriving, for CPU perf testing only, not for measuring desync."));

	static float DebugSimulateLatencyMs = 60.0f;
	static FAutoConsoleVariableRef CVarDebugSimulateLatencyMs(TEXT("p.Resim.Debug.SimulateLatencyMs"), DebugSimulateLatencyMs,
		TEXT("Depth in ms (network + input buffer) of resimulations forced by p.Resim.Debug.SimulateCorrections."));

	static float DebugSimulateLatencyGTFrames = 2.4f;
	static FAutoConsoleVariableRef CVarDebugSimulateLatencyGTFrames(TEXT("p.Resim.Debug.SimulateLatencyGTFrames"), DebugSimulateLatencyGTFrames,
		TEXT("Extra depth, in recent game-thread frames, of resimulations forced by p.Resim.Debug.SimulateCorrections, for the latency the game thread adds."));

	static float DebugSimulateCorrectionIntervalMs = 1000.0f / 30.0f;
	static FAutoConsoleVariableRef CVarDebugSimulateCorrectionIntervalMs(TEXT("p.Resim.Debug.SimulateCorrectionIntervalMs"), DebugSimulateCorrectionIntervalMs,
		TEXT("Interval in ms between resimulations forced by p.Resim.Debug.SimulateCorrections, i.e. how often the server sends corrections. 0 forces one at every opportunity."));

	// Static rather than per solver: only one solver per process is expected to resimulate while this is on.
	static int32 GDebugLastResimCheckFrame = INDEX_NONE;
	static int32 GDebugLastForcedResimFrame = INDEX_NONE;
	static float GDebugSmoothedDispatchSteps = 0.0f;

	/** p.Resim.Debug.SimulateCorrections: the frame a server correction would resimulate from at this check, at the depth and rate playtests see, or INDEX_NONE. TSAN_SAFE because the shared state above is unsynchronised by design. */
	static int32 GetDebugSimulatedCorrectionFrame(const int32 CurrentFrame, const FReal StepSeconds) TSAN_SAFE
	{
		if (!bDebugSimulateCorrections || StepSeconds <= 0.0)
		{
			// Otherwise re-enabling would take the whole time it was off as one game-thread frame.
			GDebugLastResimCheckFrame = INDEX_NONE;
			return INDEX_NONE;
		}

		// The check runs once per dispatch unless p.Resim.ResimulateOnSpecifiedStep is 0, so the steps since the last one are the game-thread frame's.
		// Smoothed because the added latency tracks the last few dozen game-thread frames, not just the latest one.
		if (GDebugLastResimCheckFrame != INDEX_NONE && CurrentFrame > GDebugLastResimCheckFrame)
		{
			constexpr float DispatchStepsSmoothing = 1.0f / 30.0f;
			const float DispatchSteps = static_cast<float>(CurrentFrame - GDebugLastResimCheckFrame);
			GDebugSmoothedDispatchSteps = GDebugSmoothedDispatchSteps > 0.0f
				? FMath::Lerp(GDebugSmoothedDispatchSteps, DispatchSteps, DispatchStepsSmoothing)
				: DispatchSteps;
		}
		GDebugLastResimCheckFrame = CurrentFrame;

		const double StepMs = StepSeconds * 1000.0;

		// Rounded rather than ceiled so an interval that is a whole number of steps isn't pushed to the next one by float error.
		const int32 NumIntervalSteps = FMath::RoundToInt32(DebugSimulateCorrectionIntervalMs / StepMs);
		// A frame behind the last request means the rewind data restarted, so the stored frame is stale.
		const bool bIntervalElapsed = GDebugLastForcedResimFrame == INDEX_NONE
			|| CurrentFrame < GDebugLastForcedResimFrame
			|| CurrentFrame - GDebugLastForcedResimFrame >= NumIntervalSteps;

		const int32 NumLatencySteps = FMath::CeilToInt32(DebugSimulateLatencyMs / StepMs + DebugSimulateLatencyGTFrames * GDebugSmoothedDispatchSteps);
		const int32 LatencyResimFrame = CurrentFrame - NumLatencySteps;
		if (!bIntervalElapsed || NumLatencySteps <= 0 || LatencyResimFrame < 0)
		{
			return INDEX_NONE;
		}

		// Advanced by the interval rather than set to now, so the rate holds when it isn't a whole number of dispatches.
		// Clamped to one interval behind so a long gap without a request doesn't release a burst.
		const bool bLastFrameValid = GDebugLastForcedResimFrame != INDEX_NONE && GDebugLastForcedResimFrame <= CurrentFrame;
		GDebugLastForcedResimFrame = bLastFrameValid
			? FMath::Max(GDebugLastForcedResimFrame + NumIntervalSteps, CurrentFrame - NumIntervalSteps)
			: CurrentFrame;

		return LatencyResimFrame;
	}
#endif

	template <typename FuncType>
	void FPhysicsResimulationManager::RunInPhysicsThreadContext(FuncType&& Func)
	{
		check(IsInGameThread());

		/** A no-op unless a solver task is in flight, which only an async solver can have. */
		Solver.WaitOnPendingTasks_External();

		/** Required: without it CVD traces find no thread-local context and trip an ensure. */
		CVD_SCOPE_CONTEXT(Solver.GetChaosVDContextData());

#if PHYSICS_THREAD_CONTEXT
		/** The phase touches solver state that ensures on physics-thread context, as the stock solver tasks do. */
		FPhysicsThreadContextScope Scope(/*IsPhysicsThreadContext=*/true);
#endif
		Func();
	}

	bool FPhysicsResimulationManager::IsDriven() const
	{
		/** Acquire pairs with the game thread's release in AcquireDriver and ReleaseDriver. */
		return DriverOwner.load(std::memory_order_acquire) != nullptr;
	}

	bool FPhysicsResimulationManager::IsDrivenBy(const void* InOwner) const
	{
		return InOwner != nullptr && DriverOwner.load(std::memory_order_acquire) == InOwner;
	}

	bool FPhysicsResimulationManager::IsExternalResimOpen() const
	{
		return ExternalResimLastStep != INDEX_NONE;
	}

	bool FPhysicsResimulationManager::AcquireDriver(const void* InOwner)
	{
		check(IsInGameThread());

		if (!ensureMsgf(InOwner != nullptr, TEXT("An external resim driver must identify itself - null is the unclaimed state")))
		{
			return false;
		}

		/** The game thread is the only writer, so nothing can claim between this load and the store below. */
		const void* CurrentOwner = DriverOwner.load(std::memory_order_acquire);

		/** Idempotent for the holder: drivers re-assert every frame to survive solver swaps rather than tracking state themselves. */
		if (CurrentOwner == InOwner)
		{
			return true;
		}

		if (!ensureMsgf(CurrentOwner == nullptr,
			TEXT("External resim driver already claimed by another owner - refusing to steal it. Two drivers on one solver interleave their rewinds; the previous owner must release first.")))
		{
			return false;
		}

		DriverOwner.store(InOwner, std::memory_order_release);
		return true;
	}

	void FPhysicsResimulationManager::ReleaseDriver(const void* InOwner)
	{
		check(IsInGameThread());

		const void* CurrentOwner = DriverOwner.load(std::memory_order_acquire);

		/** Releasing an unclaimed solver is a no-op, not an error: teardown paths call this unconditionally. */
		if (CurrentOwner == nullptr)
		{
			return;
		}

		if (!ensureMsgf(CurrentOwner == InOwner,
			TEXT("External resim driver released by something other than its owner - ignoring. Releasing someone else's claim hands the solver back to the stock resim while a driver is still steering it.")))
		{
			return;
		}

		if (!ensureMsgf(!IsExternalResimOpen(), TEXT("External resim driver released mid-resim - ignoring. The stock resim would take over a solver whose rewind is still open.")))
		{
			return;
		}

		DriverOwner.store(nullptr, std::memory_order_release);
	}

	bool FPhysicsResimulationManager::QueryResimRange_External(int32& OutFirstStep, int32& OutLastStep)
	{
		OutFirstStep = INDEX_NONE;
		OutLastStep = INDEX_NONE;
		if (!ensureMsgf(IsDriven(), TEXT("QueryResimRange_External without a driver claim")) || !ensureMsgf(!IsExternalResimOpen(), TEXT("QueryResimRange_External while a resim is open")))
		{
			return false;
		}

		int32 LocalFirstStep = INDEX_NONE;
		int32 LocalLastStep = INDEX_NONE;
		RunInPhysicsThreadContext([this, &LocalFirstStep, &LocalLastStep]()
		{
			LocalFirstStep = QueryExternalResimRange_Internal(LocalLastStep);
		});
		OutFirstStep = LocalFirstStep;
		OutLastStep = LocalLastStep;
		return LocalFirstStep != INDEX_NONE;
	}

	bool FPhysicsResimulationManager::BeginResimulation_External(int32& ResimStep, int32 LastStep)
	{
		if (!ensureMsgf(IsDriven(), TEXT("BeginResimulation_External without a driver claim")))
		{
			return false;
		}

		/** A second Begin would strand the first stolen history for the solver's life and rewind again under it. */
		if (!ensureMsgf(!IsExternalResimOpen(), TEXT("BeginResimulation_External while a resim is already open (last step %d) - refusing"), ExternalResimLastStep))
		{
			return false;
		}

		bool bResult = false;
		RunInPhysicsThreadContext([this, &ResimStep, LastStep, &bResult]()
		{
			bResult = BeginExternalResim_Internal(ResimStep, LastStep);
		});
		return bResult;
	}

	void FPhysicsResimulationManager::ResimulateStep_External(int32 Step, bool bFirst)
	{
		if (!ensureMsgf(IsDriven() && IsExternalResimOpen(), TEXT("ResimulateStep_External(%d) outside an open, driven resim"), Step))
		{
			return;
		}

		RunInPhysicsThreadContext([this, Step, bFirst]()
		{
			StepExternalResim_Internal(Step, bFirst);
		});
	}

	void FPhysicsResimulationManager::EndResimulation_External()
	{
		/** Checked before the phase runs, so the ensure below sees the producer state the driver left. */
		check(IsInGameThread());

		if (!ensureMsgf(IsDriven() && IsExternalResimOpen(), TEXT("EndResimulation_External without an open, driven resim - ignoring")))
		{
			return;
		}

		/** A driver that skipped EndStepMarshalling_External would leave forward writes marshalling into a buffer nothing consumes; close the step here, and its overlay is freed with the rest. */
		if (!ensureMsgf(!Solver.GetMarshallingManager().IsResimProducerActive_External(),
			TEXT("External resim ending with a resim producer still installed - closing it; the unfinished step's writes are dropped")))
		{
			EndStepMarshalling_External(INDEX_NONE);
		}

		RunInPhysicsThreadContext([this]()
		{
			EndExternalResim_Internal();
		});
	}

	void FPhysicsResimulationManager::SetFullResimObjects_External(TConstArrayView<FConstPhysicsObjectHandle> PhysicsObjects)
	{
		/** Not gated on the claim: a driver retracts its declaration after releasing. */
		if (!ensureMsgf(!IsExternalResimOpen(), TEXT("SetFullResimObjects_External while a resim is open - refusing; the rewind already classified its particles")))
		{
			return;
		}

		RunInPhysicsThreadContext([this, PhysicsObjects]()
		{
			SetExternalResimFullResimObjects_Internal(PhysicsObjects);
		});
	}

	void FPhysicsResimulationManager::RequestResimFrame_External(int32 LocalFrame)
	{
		if (LocalFrame < 0)
		{
			return;
		}

		if (!ensureMsgf(IsDriven() && !IsExternalResimOpen(), TEXT("RequestResimFrame_External(%d) needs a driver claim and no open resim"), LocalFrame))
		{
			return;
		}

		RunInPhysicsThreadContext([this, LocalFrame]()
		{
			RequestExternalResimFrame_Internal(LocalFrame);
		});
	}

	bool FPhysicsResimulationManager::IsExternalResimOverlayApplicable_Internal() const
	{
		const FPushPhysicsData* Overlay = ExternalResimOverlayData;
		return Overlay != nullptr
			&& Overlay->InternalStep == Solver.CurrentFrame
			&& Overlay->SimCommands.IsEmpty()
			&& Overlay->SimCallbackObjectsToAdd.IsEmpty()
			&& Overlay->SimCallbackObjectsToRemove.IsEmpty();
	}

	void FPhysicsResimulationManager::SuppressRecordedWritesForRepushedProxies_Internal(FPushPhysicsData& Recorded)
	{
		/** An overlay ApplyResimStepPushData_Internal will refuse must not take the recorded writes with it, or the step runs with neither. */
		if (!bSuppressRecordedWritesForRepushedProxies || !IsExternalResimOverlayApplicable_Internal())
		{
			return;
		}

		ensure(SuppressedRecordedFlags.IsEmpty());
		SuppressedRecordedFlags.Reset();

		/** Reset rather than Empty: keeping the capacity keeps the per-step pass allocation-free. */
		TSet<const IPhysicsProxyBase*>& RepushedProxies = RepushedProxiesScratch;
		RepushedProxies.Reset();

		/** Proxy identity, not particle state: covers kinematic and dynamic bodies, and any proxy type the resim re-pushes. */
		ExternalResimOverlayData->DirtyProxiesDataBuffer.ForEachProxy([&RepushedProxies](int32 /*DataIdx*/, const FDirtyProxy& Dirty)
		{
			if (Dirty.Proxy != nullptr)
			{
				RepushedProxies.Add(Dirty.Proxy);
			}
		});

		if (RepushedProxies.IsEmpty())
		{
			return;
		}

		/** The resim re-derived these proxies, so the recorded pass is a stale second writer wherever the overlay dirtied fewer properties. */
		Recorded.DirtyProxiesDataBuffer.ForEachProxy([this, &RepushedProxies](int32 /*DataIdx*/, FDirtyProxy& Dirty)
		{
			if (Dirty.Proxy != nullptr && RepushedProxies.Contains(Dirty.Proxy))
			{
				FDirtyChaosPropertyFlags Flags = Dirty.PropertyData.GetFlags();
				SuppressedRecordedFlags.Emplace(&Dirty, Flags);
				Flags.Clear();
				Dirty.PropertyData.SetFlags(Flags);
			}
		});
	}

	void FPhysicsResimulationManager::RestoreSuppressedRecordedWrites_Internal()
	{
		for (const TPair<FDirtyProxy*, FDirtyChaosPropertyFlags>& Suppressed : SuppressedRecordedFlags)
		{
			Suppressed.Key->PropertyData.SetFlags(Suppressed.Value);
		}
		SuppressedRecordedFlags.Reset();
	}

	void FPhysicsResimulationManager::LogResimStepDynamics_Internal(int32 Step, FPushPhysicsData& Recorded)
	{
		auto LogDynamics = [Step](const TCHAR* Source, const IPhysicsProxyBase* Proxy, const FParticleDynamics& Dynamics)
		{
			UE_LOGF(LogChaos, Log, "PT | Resim step %d dynamics | %ls | %ls | accel=%ls angAccel=%ls impulseVel=%ls angImpulseVel=%ls",
				Step, Source, *GetNameSafe(Proxy->GetOwner()),
				*Dynamics.Acceleration().ToCompactString(), *Dynamics.AngularAcceleration().ToCompactString(),
				*Dynamics.LinearImpulseVelocity().ToCompactString(), *Dynamics.AngularImpulseVelocity().ToCompactString());
		};

		TSet<const IPhysicsProxyBase*> RepushedProxies;
		if (FPushPhysicsData* Overlay = ExternalResimOverlayData)
		{
			FDirtyPropertiesManager& OverlayManager = Overlay->DirtyPropertiesManager;
			Overlay->DirtyProxiesDataBuffer.ForEachProxy([&RepushedProxies, &OverlayManager, &LogDynamics, &Step](int32 DataIdx, FDirtyProxy& Dirty)
			{
				if (Dirty.Proxy == nullptr)
				{
					return;
				}

				RepushedProxies.Add(Dirty.Proxy);
				if (const FParticleDynamics* Dynamics = Dirty.PropertyData.FindDynamics(OverlayManager, DataIdx))
				{
					LogDynamics(TEXT("overlay"), Dirty.Proxy, *Dynamics);
				}
				else
				{
					UE_LOGF(LogChaos, Log, "PT | Resim step %d dynamics | overlay | %ls | re-pushed with no force", Step, *GetNameSafe(Dirty.Proxy->GetOwner()));
				}
			});
		}

		/** Mirrors the suppression's rule, so the log names the pass that actually drives each body. */
		const bool bSuppressing = bSuppressRecordedWritesForRepushedProxies && IsExternalResimOverlayApplicable_Internal();
		FDirtyPropertiesManager& RecordedManager = Recorded.DirtyPropertiesManager;
		Recorded.DirtyProxiesDataBuffer.ForEachProxy([&RepushedProxies, &RecordedManager, &LogDynamics, bSuppressing](int32 DataIdx, FDirtyProxy& Dirty)
		{
			if (Dirty.Proxy == nullptr)
			{
				return;
			}

			if (const FParticleDynamics* Dynamics = Dirty.PropertyData.FindDynamics(RecordedManager, DataIdx))
			{
				const bool bDropped = bSuppressing && RepushedProxies.Contains(Dirty.Proxy);
				LogDynamics(bDropped ? TEXT("recorded DROPPED") : TEXT("recorded APPLIED"), Dirty.Proxy, *Dynamics);
			}
		});
	}

	void FPhysicsResimulationManager::ApplyResimStepPushData_Internal()
	{
		/** Before the restore, which forgets which recorded writes were suppressed: a suppressed proxy took no snapshot in the recorded pass, so the overlay must record it. */
		RecordedProxiesScratch.Reset();
		if (ExternalResimOverlayData != nullptr)
		{
			if (const FPushPhysicsData* Recorded = FindRecordedResimPushData(Solver.CurrentFrame))
			{
				Recorded->DirtyProxiesDataBuffer.ForEachProxy([this](int32 /*DataIdx*/, const FDirtyProxy& Dirty)
				{
					if (Dirty.Proxy != nullptr)
					{
						RecordedProxiesScratch.Add(Dirty.Proxy);
					}
				});
			}
			for (const TPair<FDirtyProxy*, FDirtyChaosPropertyFlags>& Suppressed : SuppressedRecordedFlags)
			{
				RecordedProxiesScratch.Remove(Suppressed.Key->Proxy);
			}
		}

		/** The recorded pass has run; the buffer returns to history after the advance, so a later resim of this frame must see its original writes. */
		RestoreSuppressedRecordedWrites_Internal();

		if (ExternalResimOverlayData == nullptr)
		{
			return;
		}

		/** Owns the overlay until a path either parks it or lets the destructor return it to the pool, so refusal paths need not track it. Physics thread, so freeing here is safe. */
		struct FOverlayOwner
		{
			FChaosMarshallingManager& Manager;
			FPushPhysicsData* Data;
			bool bParked;

			~FOverlayOwner()
			{
				if (Data != nullptr && !bParked)
				{
					Manager.FreeData_Internal(Data);
				}
			}
		} OverlayOwner{ Solver.MarshallingManager, ExternalResimOverlayData, /*bParked*/ false };

		ExternalResimOverlayData = nullptr;
		FPushPhysicsData* Overlay = OverlayOwner.Data;

		if (Overlay->InternalStep != Solver.CurrentFrame)
		{
			/** Driver marshals and consumes one frame at a time: overlay on wrong frame is a driver bug, not a recoverable condition. */
			ensureMsgf(false, TEXT("External resim overlay stamped for frame %d applied on frame %d - dropping"),
				Overlay->InternalStep, Solver.CurrentFrame);
			return;
		}

		if (ResimConsoleVars::ShouldLogGameThreadOverlay())
		{
			UE_LOGF(LogChaos, Log, "PT | External resim overlay | frame %d | proxies %d | shapes %d | fresh inputs %d",
				Solver.CurrentFrame,
				Overlay->DirtyProxiesDataBuffer.GetDirtyProxyBucketInfo().TotalNum,
				Overlay->DirtyProxiesDataBuffer.NumDirtyShapes(),
				Overlay->SimCallbackInputs.Num());
		}

		/** Backstop: StopResimProducer_External defers these to the forward producer, so reaching here means they would be destroyed unrun. */
		const bool bOverlayHasUnrunnablePayload =
			!Overlay->SimCommands.IsEmpty() || !Overlay->SimCallbackObjectsToAdd.IsEmpty() || !Overlay->SimCallbackObjectsToRemove.IsEmpty();
		if (bOverlayHasUnrunnablePayload)
		{
			ensureMsgf(false, TEXT("External resim overlay for frame %d still carries payloads this path cannot run (SimCommands=%d, CallbacksToAdd=%d, CallbacksToRemove=%d); StopResimProducer_External should have deferred them. Refusing the overlay."),
				Solver.CurrentFrame, Overlay->SimCommands.Num(), Overlay->SimCallbackObjectsToAdd.Num(), Overlay->SimCallbackObjectsToRemove.Num());

			/** Dropped whole: applying the proxy half while discarding commands would leave the sim inconsistent. */
			return;
		}

		/** Inputs first, matching ProcessPushedData_Internal; installed after the recorded pass, so a callback the replay wrote to sees its replayed input instead of the recorded one. */
		for (const FSimCallbackInputAndObject& InputAndCallbackObj : Overlay->SimCallbackInputs)
		{
			/** A callback registered during the replay is added on the forward frame; installing here would leave it a pooled input that FinalizeCallbackData_Internal never clears. */
			if (!Solver.SimCallbackObjects.Contains(InputAndCallbackObj.CallbackObject))
			{
				continue;
			}

			Solver.SetCallbackCurrentInput_Internal(InputAndCallbackObj.CallbackObject, InputAndCallbackObj.Input);
		}

		/** Only proxies the recorded pass snapshotted are suppressed; a second snapshot of those would record post-push state, while every other proxy must record normally. */
		FRewindData* const RewindData = Solver.GetRewindData();
		const TSet<const IPhysicsProxyBase*>* const PrevSuppressed = RewindData != nullptr ? RewindData->GetGTDirtyRecordingSuppressedProxies() : nullptr;
		if (RewindData != nullptr)
		{
			RewindData->SetGTDirtyRecordingSuppressedProxies(&RecordedProxiesScratch);
		}
		ON_SCOPE_EXIT
		{
			if (RewindData != nullptr)
			{
				RewindData->SetGTDirtyRecordingSuppressedProxies(PrevSuppressed);
			}
		};

		Solver.ProcessSinglePushedData_Internal(*Overlay);

		/** Parked, not freed: freeing here would release the inputs before the advance consumes them. */
		if (!ensure(ExternalResimOverlayPendingFree == nullptr))
		{
			/** Free the previous one rather than overwriting the pointer and leaking it. */
			Solver.MarshallingManager.FreeData_Internal(ExternalResimOverlayPendingFree);
		}
		ExternalResimOverlayPendingFree = Overlay;
		OverlayOwner.bParked = true;
	}

	void FPhysicsResimulationManager::FreeStrandedResimOverlays_Internal()
	{
		/** See StrandedResimOverlays. */
		for (FPushPhysicsData* Stranded : StrandedResimOverlays)
		{
			if (Stranded != nullptr)
			{
				Solver.MarshallingManager.FreeData_Internal(Stranded);
			}
		}
		StrandedResimOverlays.Reset();
	}

	void FPhysicsResimulationManager::FreeAllResimOverlays_Internal()
	{
		/** Never consumed: its step bailed on the bounds guard, or the resim ended before that step ran at all. */
		if (ExternalResimOverlayData)
		{
			Solver.MarshallingManager.FreeData_Internal(ExternalResimOverlayData);
			ExternalResimOverlayData = nullptr;
		}

		/** Applied but still parked for the post-advance free, because the step returned between the apply and the advance. */
		FreeExternalResimOverlay_Internal();

		/** Stranded by the game thread with no further StepExternalResim_Internal coming to drain them. */
		FreeStrandedResimOverlays_Internal();
	}

	void FPhysicsResimulationManager::FreeExternalResimOverlay_Internal()
	{
		if (ExternalResimOverlayPendingFree == nullptr)
		{
			return;
		}

		/** Releases the inputs the resim allocated here, safe only now the advance has consumed them; recorded inputs stay with the recorded buffer. */
		Solver.MarshallingManager.FreeData_Internal(ExternalResimOverlayPendingFree);
		ExternalResimOverlayPendingFree = nullptr;
	}

	/** Externally driven resim phases: a 1:1 decomposition of ConditionalApplyRewind_Internal, so a game-thread driver can interleave its own work. */

	int32 FPhysicsResimulationManager::QueryExternalResimRange_Internal(int32& OutLastStep)
	{
		OutLastStep = INDEX_NONE;

		/** Same guard as the stock loop, minus the IRewindCallback requirement: an externally seeded resim frame must be honoured when no callback exists. */
		if (Solver.IsShuttingDown() || !Solver.MRewindData.IsValid() || Solver.GetEvolution()->IsResimming())
		{
			return INDEX_NONE;
		}

		/** Every query, not only at Begin: a body declared before its particle existed records history as a follower until it is forced. */
		RefreshExternalResimFullResimObjects_Internal();

		const int32 LastStep = Solver.MRewindData->CurrentFrame() - 1;

		int32 ResimStep = INDEX_NONE;
		if (Solver.MRewindCallback)
		{
			/** Callback present, for example the NetworkPhysicsComponent path: poll it exactly as before. */
			ResimStep = Solver.MRewindCallback->TriggerRewindIfNeeded_Internal(LastStep);
		}
		else
		{
			/** No callback: honour the frame the driver seeded on rewind data, validated against history and the BlockResim fence. */
			ResimStep = Solver.MRewindData->FindValidResimFrame(Solver.MRewindData->GetResimFrame());
		}

		if (ResimStep < 0)
		{
			/** No valid resim frame: clear ResimFrame as the solver-driven loop does and report nothing to do. */
			Solver.MRewindData->SetResimFrame(INDEX_NONE);
			Solver.GetEvolution()->GetIslandManager().ResetParticleResimFrame();
			return INDEX_NONE;
		}

		OutLastStep = LastStep;
		return ResimStep;
	}

	bool FPhysicsResimulationManager::BeginExternalResim_Internal(int32& ResimStep, int32 LastStep)
	{
		/** Bubble resim seeds only from particle-attributed requests and ignores the FullResim declaration, so a frame-only external request would freeze every body. */
		if (ResimConsoleVars::bIsBubbleResimEnabled)
		{
			static bool bWarnedBubbleResim = false;
			if (!bWarnedBubbleResim)
			{
				bWarnedBubbleResim = true;
				UE_LOGF(LogChaos, Warning, "BeginExternalResim_Internal | refused: p.Chaos.BubbleResim.Enable is not supported with an external resim driver");
			}
			return false;
		}

		/** Enter only when the rewind is both possible and allowed; false tells the driver not to call Step or End. */
		if (!Solver.MRewindData.IsValid() || !Solver.MRewindData->CanRewindToFrame(ResimStep) || !Solver.MRewindData->AllowRewindToFrame(ResimStep))
		{
#if DEBUG_REWIND_DATA
			UE_LOGF(LogChaos, Log, "CLIENT | PT | BeginExternalResim_Internal | Resim refused (CanRewind/AllowRewind false) | Resim Frame = %d | Last Frame = %d | History = %d", ResimStep, LastStep, Solver.MarshallingManager.GetNumHistory_Internal());
#endif
			return false;
		}

		/** The stolen history is anchored at the head, so a LastStep anywhere else would index every step against the wrong frame. */
		if (!ensureMsgf(LastStep == Solver.MRewindData->CurrentFrame() - 1, TEXT("BeginResimulation_External: LastStep %d is not the head frame %d - refusing"), LastStep, Solver.MRewindData->CurrentFrame() - 1))
		{
			return false;
		}

		const int32 RequestedNumResimSteps = Solver.MRewindData->CurrentFrame() - ResimStep;

		/** Steal, clamp to the push-data history, then rewind; the resim must reach the head frame or sync state is never restored. */
		ExternalResimConsumerData = Solver.MarshallingManager.GetConsumerData_Internal();
		ExternalResimRecordedPushData = Solver.MarshallingManager.StealHistory_Internal(RequestedNumResimSteps);

		const int32 NumResimSteps = ExternalResimRecordedPushData.Num();
		if (NumResimSteps <= 0)
		{
			/** Nothing to resimulate: undo the steal and refuse. */
			ExternalResimRecordedPushData.Reset();
			ExternalResimConsumerData = nullptr;
			return false;
		}

		const int32 EffectiveResimStep = LastStep - (NumResimSteps - 1);
		if (EffectiveResimStep != ResimStep)
		{
			/** Log, not Warning: a request deeper than the history is clamped, not broken. */
			if (ResimConsoleVars::ShouldLogSyncState())
			{
				UE_LOGF(LogChaos, Log, "BeginExternalResim_Internal | resim start clamped %d -> %d (push-data history has %d of %d requested frames)",
					ResimStep, EffectiveResimStep, NumResimSteps, RequestedNumResimSteps);
			}
			ResimStep = EffectiveResimStep;
		}

		/** Again right before the rewind, which is what reads the forced set. */
		const int32 NumFullResimDeclared = RefreshExternalResimFullResimObjects_Internal();

		if (ResimConsoleVars::ShouldLogSyncState())
		{
			/** The stolen history is indexed positionally, so the newest InternalStep must equal LastStep or every step consumes the wrong frame. */
			const FPushPhysicsData* Newest = ExternalResimRecordedPushData[0];
			const FPushPhysicsData* Oldest = ExternalResimRecordedPushData[NumResimSteps - 1];
			UE_LOGF(LogChaos, Log, "Resim sync | BEGIN external resim | steps %d..%d (%d) | RewindData CurFrame=%d LatestFrame=%d | requested %d, stole %d | history newest InternalStep=%d (expect %d) oldest=%d (expect %d) | forced FullResim %d of %d declared",
				ResimStep, LastStep, (LastStep - ResimStep) + 1, Solver.MRewindData->CurrentFrame(), Solver.MRewindData->GetLatestFrame(),
				RequestedNumResimSteps, NumResimSteps,
				Newest ? Newest->InternalStep : INDEX_NONE, LastStep,
				Oldest ? Oldest->InternalStep : INDEX_NONE, ResimStep,
				NumFullResimDeclared, ExternalResimFullResimObjects.Num());
		}

		Solver.SetIsResimming(true);
		Solver.CurrentFrame = ResimStep;

		/** Latched for the whole rewind so DesyncIfNecessary need not ask the solver per object per phase. */
		Solver.MRewindData->SetResimDrivenExternally(true);

#if WITH_CHAOS_VISUAL_DEBUGGER
		/** Frame opened here, closed and reopened per step, closed in End; without it the resim produces no CVD frames at all. */
		bExternalResimCVDTracing = FChaosVisualDebuggerTrace::IsTracing();
		bExternalResimCVDTracingDetails = bExternalResimCVDTracing && CVDDC_ResimDetails->IsChannelEnabled();
		if (bExternalResimCVDTracing)
		{
			CVD_TRACE_SOLVER_START_FRAME(FPhysicsSolverBase, Solver);
		}
#endif

		Solver.MRewindData->RewindToFrame(ResimStep);

#if DEBUG_REWIND_DATA
		UE_LOGF(LogChaos, Warning, "CLIENT | PT | BeginExternalResim_Internal | PERFORMING RESIMULATION | Resim From Frame = %d | Num Steps = %d | To Current Frame: %d", ResimStep, NumResimSteps, Solver.CurrentFrame);
#endif

		ExternalResimFirstStep = ResimStep;
		ExternalResimLastStep = LastStep;
		ExternalResimStartTime = FPlatformTime::Seconds();
		return true;
	}

	FPushPhysicsData* FPhysicsResimulationManager::FindRecordedResimPushData(int32 Step) const
	{
		/** History sorted latest-first: frame Step lives at index LastStep - Step. */
		const int32 Idx = ExternalResimLastStep - Step;
		return ExternalResimRecordedPushData.IsValidIndex(Idx) ? ExternalResimRecordedPushData[Idx] : nullptr;
	}

	void FPhysicsResimulationManager::BeginStepMarshalling_External(int32 Step)
	{
		check(IsInGameThread());

		if (!ensureMsgf(IsDriven() && IsExternalResimOpen(), TEXT("BeginStepMarshalling_External(%d) outside an open, driven resim"), Step))
		{
			return;
		}

		/** StartResimProducer_External's quiescence precondition, checked where it is knowable: Begin drained and the phases run inline. */
		if (!ensureMsgf(Solver.IsPendingTasksComplete(),
			TEXT("BeginStepMarshalling_External entered with solver tasks still in flight - swapping the producer now would race the physics thread")))
		{
			return;
		}

		/** Checked before the parking below: a nested call would drop the forward inputs the open bracket parked and park the replay's own inputs in their place. */
		if (!ensureMsgf(!Solver.GetMarshallingManager().IsResimProducerActive_External(), TEXT("BeginStepMarshalling_External(%d) while a step marshalling bracket is already open - ignoring"), Step))
		{
			return;
		}

		FPushPhysicsData* Recorded = FindRecordedResimPushData(Step);
		if (Recorded == nullptr)
		{
			return;
		}

		/** Every live producer input is in the forward producer's list, so parking that list leaves each callback to allocate a fresh input for the replayed step; recorded inputs are never written. */
		ExternalResimParkedProducerInputs.Reset();
		for (const FSimCallbackInputAndObject& InputAndCallbackObj : Solver.MarshallingManager.GetProducerData_External()->SimCallbackInputs)
		{
			ISimCallbackObject* Callback = InputAndCallbackObj.CallbackObject;
			if (Callback != nullptr && InputAndCallbackObj.Input != nullptr && Solver.GetCallbackProducerInput_External(Callback) == InputAndCallbackObj.Input)
			{
				ExternalResimParkedProducerInputs.Add({ Callback, InputAndCallbackObj.Input });
				Solver.SetCallbackProducerInput_External(Callback, nullptr);
			}
		}

		/** Start the resim producer: the resimulated step's ordinary physics writes marshal for Step, stamped with the original time rather than now. */
		Solver.MarshallingManager.StartResimProducer_External(Step, Recorded->StartTime, Recorded->ExternalDt);
	}

	void FPhysicsResimulationManager::EndStepMarshalling_External(int32 Step)
	{
		check(IsInGameThread());

		if (!ensureMsgf(IsDriven() && IsExternalResimOpen(), TEXT("EndStepMarshalling_External(%d) outside an open, driven resim"), Step))
		{
			return;
		}

		if (!Solver.MarshallingManager.IsResimProducerActive_External())
		{
			return;
		}

		FPushPhysicsData* ResimData = nullptr;
		{
			/** The same handoff as a forward frame; DynamicsWeight 1 because a resimulated step is one whole frame, never sub-stepped. */
			UE_CHAOS_ASYNC_INITBODY_WRITESCOPELOCK(Solver.MarshallingManager.GetMarshallingManagerLock());
			ResimData = Solver.MarshallingManager.GetProducerData_External();
			Solver.MarshalDirtyProxiesToPushData_External(*ResimData, /*DynamicsWeight*/ FReal(1));
		}

		/** Every input here was allocated for the replay; one step owns it, and NumSteps starting at 0 would trip Release_Internal's ensure and leak. */
		for (FSimCallbackInputAndObject& InputAndCallbackObj : ResimData->SimCallbackInputs)
		{
			Solver.SetCallbackProducerInput_External(InputAndCallbackObj.CallbackObject, nullptr);
			InputAndCallbackObj.Input->SetNumSteps_External(1);
		}

		/** Stranded for the physics thread: this is game-thread code and the pool has a single physics-thread producer. */
		if (ExternalResimOverlayData)
		{
			StrandedResimOverlays.Add(ExternalResimOverlayData);
			ExternalResimOverlayData = nullptr;
		}

		/** Restore the forward frame's producer and hand this buffer to the step that consumes it. */
		ExternalResimOverlayData = Solver.MarshallingManager.StopResimProducer_External();

		for (const FParkedProducerInput& Parked : ExternalResimParkedProducerInputs)
		{
			Solver.SetCallbackProducerInput_External(Parked.Callback, Parked.Input);
		}
		ExternalResimParkedProducerInputs.Reset();
	}

	void FPhysicsResimulationManager::StepExternalResim_Internal(int32 Step, bool bFirst)
	{
		/** The game thread may have stranded an overlay, and this is the next physics-thread phase to run. */
		FreeStrandedResimOverlays_Internal();

		/** A step that did not advance leaves the solver behind the driver, so the rest of the range cannot run either. */
		if (bExternalResimStalled)
		{
			return;
		}

		/** Steps are consumed in order from the rewind frame; anything else would advance the solver past a frame it never simulated. */
		/** Refused without stalling: the solver stays on its own frame, so EndExternalResim_Internal can still finish the range from there. */
		if (!ensureMsgf(Step == Solver.CurrentFrame, TEXT("ResimulateStep_External step %d is not the solver's current frame %d - not advancing"), Step, Solver.CurrentFrame))
		{
			return;
		}

		/** Only process frames we have recorded push data for. */
		FPushPhysicsData* PushData = FindRecordedResimPushData(Step);
		if (PushData == nullptr)
		{
			/** Ungated: a skipped step leaves the resim short of the head frame, so nothing restores sync state and the next rewind's ensure catches it. */
			UE_LOGF(LogChaos, Warning, "Resim sync | STEP %d SKIPPED - no recorded push data (LastStep=%d, history=%d). The resim cannot reach its head frame, so sync state will NOT be restored.",
				Step, ExternalResimLastStep, ExternalResimRecordedPushData.Num());
			bExternalResimStalled = true;
			return;
		}

		/** The history is indexed positionally, so a gap in it would hand this step another frame's writes. */
		if (!ensureMsgf(PushData->InternalStep == Step, TEXT("External resim step %d found recorded push data for step %d - not advancing"), Step, PushData->InternalStep))
		{
			bExternalResimStalled = true;
			return;
		}

		const bool bLogSyncState = ResimConsoleVars::ShouldLogSyncState();
		if (bLogSyncState)
		{
			/** final=1 marks the step whose FinishFrame restores sync state. */
			const int32 PreCurFrame = Solver.MRewindData->CurrentFrame();
			UE_LOGF(LogChaos, Log, "Resim sync | STEP %d (bFirst=%d) | PushData InternalStep=%d | CurFrame=%d LatestFrame=%d | final=%d",
				Step, bFirst ? 1 : 0, PushData->InternalStep, PreCurFrame, Solver.MRewindData->GetLatestFrame(),
				((PreCurFrame + 1) == Solver.MRewindData->GetLatestFrame()) ? 1 : 0);
		}

#if WITH_CHAOS_VISUAL_DEBUGGER
		/** One CVD solver frame per resimulated step so the resim shows as a sequence; bFirst excluded because Begin already opened that frame. */
		if (bExternalResimCVDTracing && !bFirst)
		{
			CVD_TRACE_SOLVER_END_FRAME(FPhysicsSolverBase, Solver);
			CVD_TRACE_SOLVER_START_FRAME(FPhysicsSolverBase, Solver);
		}

		if (bExternalResimCVDTracingDetails)
		{
			CVD_SCOPE_TRACE_SOLVER_STEP(CVDDC_ResimDetails, TEXT("Resim Step Start"));
			CVD_TRACE_PARTICLES_SOA(Solver.GetEvolution()->GetParticles(), &Solver.GetEvolution()->GetRigidClustering());
		}
#endif

		if (!bFirst && !Solver.bUseCollisionResimCache)
		{
			Solver.MRewindData->StepNonResimParticles(Step);
		}

		if (PhysicsReplicationCVars::ResimulationCVars::bApplyTargetsWhileResimulating || bFirst)
		{
			// Update all the particles having received a target from the server
			Solver.MRewindData->ApplyTargets(Step, bFirst);
		}

		if (bFirst)
		{
			Solver.MTime = PushData->StartTime;	// not sure if sub-steps have proper StartTime so just do this once and let solver evolve remaining time
			Solver.GetEvolution()->ResetCollisions();

			/** On rewind, refresh the spatial acceleration from the rewound particle state. */
			const FReal BoundsExpansion = Solver.GetEvolution()->GetCollisionConstraints().GetDetectorSettings().BoundsExpansion;
			auto ReseedForResim = [this, BoundsExpansion](Chaos::FTransientPBDRigidParticleHandle& Particle)
				{
					if (Particle.HasCollision())
					{
						Particle.UpdateWorldSpaceState(FRigidTransform3(Particle.GetX(), Particle.GetR()), FVec3(BoundsExpansion));
						Solver.GetEvolution()->DirtyParticle(Particle);
					}
				};
			for (Chaos::FTransientPBDRigidParticleHandle& Particle : Solver.GetParticles().GetNonDisabledDynamicView())
			{
				ReseedForResim(Particle);
			}
			for (Chaos::FTransientPBDRigidParticleHandle& Particle : Solver.GetParticles().GetActiveMovingKinematicParticlesView())
			{
				ReseedForResim(Particle);
			}
			Solver.GetEvolution()->ComputeIntermediateSpatialAcceleration();
		}

		Solver.GetEvolution()->SetReset(bFirst);

		/** Null-checked unlike the stock loop: an externally driven resim can run with no rewind callback at all. */
		if (Solver.MRewindCallback)
		{
			Solver.MRewindCallback->PreResimStep_Internal(Step, bFirst);
		}

		if (ResimConsoleVars::ShouldLogGameThreadOverlay())
		{
			LogResimStepDynamics_Internal(Step, *PushData);
		}

		/** Before the advance consumes PushData: the overlay is applied after it, so properties it does not carry would otherwise survive from the original pass. */
		SuppressRecordedWritesForRepushedProxies_Internal(*PushData);

#if !(UE_BUILD_SHIPPING || UE_BUILD_TEST)
		const bool bLogParticleState = ResimConsoleVars::ShouldLogParticleState();

		/** Captured before the advance overwrites X; a kinematic's velocity is (target - X) / Dt, so the pair localises a wrong velocity to one side or the other. */
		TArray<FVec3, TInlineAllocator<8>> PreStepX;
		if (bLogParticleState)
		{
			/** The previous step's advance may have destroyed a declared particle. */
			InvalidateDestroyedFullResimObjects_Internal();

			PreStepX.Reserve(ExternalResimFullResimObjects.Num());
			for (const FExternalResimFullResimEntry& Entry : ExternalResimFullResimObjects)
			{
				PreStepX.Add(Entry.ResolvedParticle != nullptr ? Entry.ResolvedParticle->GetX() : FVec3(0));
			}
		}
#endif

		/** Advance without the game-thread callbacks, since this runs during the physics tick. Increments Solver.CurrentFrame and frees PushData back to history. */
		FSolverTasksPTOnly ImmediateTask(Solver, PushData);
		ImmediateTask.AdvanceSolver();

		/** The advance returned this buffer to history, so drop our claim; whatever stays claimed is what EndExternalResim_Internal has to return. */
		ExternalResimRecordedPushData[ExternalResimLastStep - Step] = nullptr;

#if !(UE_BUILD_SHIPPING || UE_BUILD_TEST)
		if (bLogParticleState)
		{
			/** This advance may have destroyed a declared particle. */
			InvalidateDestroyedFullResimObjects_Internal();

			/** Counts first: an empty or unresolved declaration set distinguishes "never declared" from "declared but classified ResimAsFollower". */
			int32 NumResolved = 0;
			for (const FExternalResimFullResimEntry& Entry : ExternalResimFullResimObjects)
			{
				NumResolved += (Entry.ResolvedParticle != nullptr) ? 1 : 0;
			}

			UE_LOGF(LogChaos, Log, "Resim particle | step %d | declared=%d resolved=%d", Step, ExternalResimFullResimObjects.Num(), NumResolved);

			for (int32 Idx = 0; Idx < ExternalResimFullResimObjects.Num(); ++Idx)
			{
				const FGeometryParticleHandle* Handle = ExternalResimFullResimObjects[Idx].ResolvedParticle;
				if (Handle == nullptr)
				{
					UE_LOGF(LogChaos, Warning, "Resim particle | step %d | entry %d UNRESOLVED - classifies as ResimAsFollower and is driven from recorded history", Step, Idx);
					continue;
				}

				const FGenericParticleHandle Generic = const_cast<FGeometryParticleHandle*>(Handle);
				const FKinematicTarget& Target = Generic->KinematicTarget();
				const bool bHasTarget = Target.GetMode() == EKinematicTargetMode::Position;

				/** ResimType is the gate StepNonResimParticles reads: ResimAsFollower means this particle was snapped from recorded history before the push data landed. */
				UE_LOGF(LogChaos, Log, "Resim particle | step %d | preX=%ls | target=%ls | postX=%ls | V=%ls | mode=%d | resimType=%d",
					Step,
					*PreStepX[Idx].ToCompactString(),
					bHasTarget ? *Target.GetPosition().ToCompactString() : TEXT("<none>"),
					*Generic->GetX().ToCompactString(),
					*Generic->GetV().ToCompactString(),
					static_cast<int32>(Target.GetMode()),
					static_cast<int32>(Handle->ResimType()));
			}
		}
#endif

		/** After the advance: the overlay's inputs are installed during ProcessPushData, so releasing earlier hands the step a zeroed, pooled input. */
		FreeExternalResimOverlay_Internal();

		if (Solver.MRewindCallback)
		{
			Solver.MRewindCallback->PostResimStep_Internal(Step);
		}

		Solver.MLastDt = Solver.GetAsyncDeltaTime();

		if (bLogSyncState)
		{
			/** Pairs with the pre-advance line: CurFrame must have advanced by exactly 1. */
			UE_LOGF(LogChaos, Log, "Resim sync | STEP %d done | CurFrame=%d LatestFrame=%d", Step, Solver.MRewindData->CurrentFrame(), Solver.MRewindData->GetLatestFrame());
		}
	}

	void FPhysicsResimulationManager::EndExternalResim_Internal()
	{
		/** A driver that ends early would leave the solver frame behind the marshalling and rewind heads, so finish the range on the recorded push data alone. */
		if (Solver.MRewindData->IsResim() && !bExternalResimStalled && Solver.CurrentFrame <= ExternalResimLastStep)
		{
			UE_LOGF(LogChaos, Warning, "Resim sync | END external resim %d steps short of head | finishing on recorded push data", ExternalResimLastStep - Solver.CurrentFrame + 1);
			for (int32 Step = Solver.CurrentFrame; Step <= ExternalResimLastStep && !bExternalResimStalled; ++Step)
			{
				StepExternalResim_Internal(Step, /*bFirst=*/Step == ExternalResimFirstStep);
			}
		}

		/** Checked before EndResim so it reports the frame the resim reached. Ungated: stopping short of head is a broken invariant. */
		if (Solver.MRewindData->IsResim())
		{
			UE_LOGF(LogChaos, Warning, "Resim sync | END external resim did NOT reach head | CurFrame=%d LatestFrame=%d (short by %d) | sync state was NOT restored; the next rewind will trip its InSync ensure",
				Solver.MRewindData->CurrentFrame(), Solver.MRewindData->GetLatestFrame(), Solver.MRewindData->GetLatestFrame() - Solver.MRewindData->CurrentFrame());
		}
		else if (ResimConsoleVars::ShouldLogSyncState())
		{
			UE_LOGF(LogChaos, Log, "Resim sync | END external resim reached head | CurFrame=%d LatestFrame=%d",
				Solver.MRewindData->CurrentFrame(), Solver.MRewindData->GetLatestFrame());
		}

		Solver.MRewindData->EndResim();
		Solver.MRewindData->SetResimDrivenExternally(false);

#if WITH_CHAOS_VISUAL_DEBUGGER
		if (bExternalResimCVDTracing)
		{
			CVD_TRACE_SOLVER_END_FRAME(FPhysicsSolverBase, Solver);
		}
		bExternalResimCVDTracing = false;
		bExternalResimCVDTracingDetails = false;
#endif

		Solver.MarshallingManager.SetConsumerData_Internal(ExternalResimConsumerData);
		Solver.GetEvolution()->GetIslandManager().ResetParticleResimFrame();

		Solver.SetIsResimming(false);
		Solver.GetEvolution()->SetReset(false);

		/** A step that bailed on its bounds guard can leave an overlay behind in any of three states, none of which may survive into the next resim. */
		FreeAllResimOverlays_Internal();

		/** Report timing as the stock loop does, or readers see zero for every externally driven resim. */
		if (Solver.MRewindCallback)
		{
			FResimDebugInfo DebugInfo;
			DebugInfo.ResimTime = FPlatformTime::Seconds() - ExternalResimStartTime;
			Solver.MRewindCallback->SetResimDebugInfo_Internal(DebugInfo);
		}

		/** Steps the driver never resimulated still hold stolen buffers, and Reset alone would strand them outside the pool. Oldest first, because FreeDataToHistory_Internal inserts at the front. */
		for (int32 Idx = ExternalResimRecordedPushData.Num() - 1; Idx >= 0; --Idx)
		{
			if (FPushPhysicsData* Unconsumed = ExternalResimRecordedPushData[Idx])
			{
				Solver.MarshallingManager.FreeDataToHistory_Internal(Unconsumed);
			}
		}

		ExternalResimRecordedPushData.Reset();
		ExternalResimConsumerData = nullptr;
		ExternalResimFirstStep = INDEX_NONE;
		ExternalResimLastStep = INDEX_NONE;
		ExternalResimStartTime = 0.0;
		bExternalResimStalled = false;
	}

	int32 FPhysicsResimulationManager::RefreshExternalResimFullResimObjects_Internal()
	{
		if (!Solver.MRewindData.IsValid() || ExternalResimFullResimObjects.IsEmpty())
		{
			return 0;
		}

		InvalidateDestroyedFullResimObjects_Internal();

		int32 NumResolved = 0;
		FReadPhysicsObjectInterface_Internal Interface = FPhysicsObjectInternalInterface::GetRead();
		for (FExternalResimFullResimEntry& Entry : ExternalResimFullResimObjects)
		{
			if (Entry.ResolvedParticle != nullptr)
			{
				++NumResolved;
				continue;
			}

			if (const FGeometryParticleHandle* Handle = Interface.GetParticle(Entry.PhysicsObject))
			{
				Solver.MRewindData->ForceFullResim(Handle, true);
				Entry.ResolvedParticle = Handle;
				++NumResolved;
			}
		}

		return NumResolved;
	}

	void FPhysicsResimulationManager::InvalidateDestroyedFullResimObjects_Internal()
	{
		/** Re-resolved through the physics object, which OnPhysicsObjectDestroyed_Internal keeps valid; a reused particle address cannot pass this check. */
		FReadPhysicsObjectInterface_Internal Interface = FPhysicsObjectInternalInterface::GetRead();
		for (FExternalResimFullResimEntry& Entry : ExternalResimFullResimObjects)
		{
			if (Entry.ResolvedParticle != nullptr && Interface.GetParticle(Entry.PhysicsObject) != Entry.ResolvedParticle)
			{
				Entry.ResolvedParticle = nullptr;
			}
		}
	}

	void FPhysicsResimulationManager::OnPhysicsObjectDestroyed_Internal(FConstPhysicsObjectHandle PhysicsObject)
	{
		for (FExternalResimFullResimEntry& Entry : ExternalResimFullResimObjects)
		{
			if (PhysicsObject == nullptr || Entry.PhysicsObject != PhysicsObject)
			{
				continue;
			}

			/** Pointer-identity removal, in case this proxy type destroys its particles without removing them from the forced set. */
			if (Entry.ResolvedParticle != nullptr && Solver.MRewindData.IsValid())
			{
				Solver.MRewindData->ForceFullResim(Entry.ResolvedParticle, false);
			}

			/** Nulled rather than removed: the per-step particle log indexes entries across the advance that frees proxies. */
			Entry.PhysicsObject = nullptr;
			Entry.ResolvedParticle = nullptr;
		}
	}

	void FPhysicsResimulationManager::SetExternalResimFullResimObjects_Internal(TConstArrayView<FConstPhysicsObjectHandle> PhysicsObjects)
	{
		/** Recorded even with no rewind data yet: the driver only re-declares when its tracked set changes, so dropping it here would lose it permanently. */
		const bool bCanForceNow = Solver.MRewindData.IsValid();

		FReadPhysicsObjectInterface_Internal Interface = FPhysicsObjectInternalInterface::GetRead();

		/** A destroyed particle's address may already belong to a new particle, which a retraction by pointer would un-force. */
		InvalidateDestroyedFullResimObjects_Internal();

		/** Retracted through the cached pointer, never by re-resolving: the previous entries are most likely dead here, and ForceFullResim only removes by pointer identity. */
		for (const FExternalResimFullResimEntry& PreviousEntry : ExternalResimFullResimObjects)
		{
			if (bCanForceNow && PreviousEntry.ResolvedParticle != nullptr)
			{
				Solver.MRewindData->ForceFullResim(PreviousEntry.ResolvedParticle, false);
			}
		}
		ExternalResimFullResimObjects.Reset();

		for (const FConstPhysicsObjectHandle& PhysicsObject : PhysicsObjects)
		{
			if (PhysicsObject == nullptr)
			{
				continue;
			}

			/** Stored whether or not it resolves: an unresolved entry is what the refresh exists to retry, and it can only retry what is recorded. */
			FExternalResimFullResimEntry& Entry = ExternalResimFullResimObjects.AddDefaulted_GetRef();
			Entry.PhysicsObject = PhysicsObject;

			/** Left unresolved without rewind data: Refresh skips resolved entries, so resolving now without forcing would strand this one. */
			if (bCanForceNow)
			{
				Entry.ResolvedParticle = Interface.GetParticle(PhysicsObject);

				if (Entry.ResolvedParticle != nullptr)
				{
					Solver.MRewindData->ForceFullResim(Entry.ResolvedParticle, true);
				}
			}
		}
	}

	void FPhysicsResimulationManager::RequestExternalResimFrame_Internal(int32 LocalFrame)
	{
		if (!Solver.MRewindData.IsValid())
		{
			return;
		}

		/** The driver requests after its sub-tick loop; as a request of the next frame it would take the newer of itself and a request made during the last step, which then never resimulates. */
		const int32 LastSimulatedFrame = Solver.MRewindData->CurrentFrame() - 1;
		Solver.MRewindData->RequestResimulationAttributedToFrame(LocalFrame, LastSimulatedFrame);
	}

	void FPhysicsResimulationManager::ConditionalApplyRewind_Internal()
	{
		/** An external driver steers the rewind one frame at a time, so the stock loop must not run. */
		if (IsDriven())
		{
			return;
		}

		// Note: checking Solver.MRewindData->IsResim() can lead to recursion into this function on the last resim frame since the call to AdvanceSolver is what advances RewindData's internal frame
		if(!Solver.IsShuttingDown() && Solver.ShouldApplyRewindCallbacks() && !Solver.GetEvolution()->IsResimming())
		{
			const int32 LastStep = Solver.MRewindData->CurrentFrame() - 1;

#if !UE_BUILD_SHIPPING || ENABLE_PGO_PROFILE
			const int32 DebugCorrectionFrame = GetDebugSimulatedCorrectionFrame(Solver.MRewindData->CurrentFrame(), Solver.GetAsyncDeltaTime());
			if (DebugCorrectionFrame != INDEX_NONE)
			{
				Solver.MRewindData->RequestResimulationAttributedToFrame(DebugCorrectionFrame, LastStep);
			}
#endif

			const int32 ResimStep = Solver.MRewindCallback->TriggerRewindIfNeeded_Internal(LastStep);
			const int32 NumResimSteps = Solver.MRewindData->CurrentFrame() - ResimStep;

			if (ResimStep < 0)
			{
				// Clear ResimFrame if no valid resim frame was found
				Solver.MRewindData->SetResimFrame(INDEX_NONE);
				Solver.GetEvolution()->GetIslandManager().ResetParticleResimFrame();
				return;
			}

#if !(UE_BUILD_SHIPPING || UE_BUILD_TEST)
			const bool bEnableNetworkPredictionDebug = FPhysicsSolverBase::IsNetworkPhysicsPredictionEnabled() && FPhysicsSolverBase::CanDebugNetworkPhysicsPrediction();
			if (bEnableNetworkPredictionDebug)
			{
				UE_LOGF(LogChaos, Log, "	-> Trying to Rewind Frame = %d | At Time = %f | Num Steps = %d | Resim Step = %d | Last Step = %d | Manager Size = %d", Solver.CurrentFrame,  Solver.MTime, NumResimSteps, ResimStep, LastStep, Solver.MarshallingManager.GetNumHistory_Internal());
				for(Chaos::FTransientPBDRigidParticleHandle& Handle : Solver.GetParticles().GetNonDisabledDynamicView())
				{
					if(!Handle.IsSleeping())
					{
						UE_LOGF(LogChaos, Log, "Particle Dynamic At Position = %ls | Velocity = %ls | Quaternion = %ls | Omega = %ls",
							*Handle.GetX().ToString(), *Handle.GetV().ToString(), *Handle.GetR().ToString(), *Handle.GetW().ToString());
					}
					else
					{
						UE_LOGF(LogChaos, Log, "Particle Sleeping At Position = %ls | Velocity = %ls | Quaternion = %ls | Omega = %ls", 
							*Handle.GetX().ToString(), *Handle.GetV().ToString(), *Handle.GetR().ToString(), *Handle.GetW().ToString());
					}
				}
			}
#endif

			{
				QUICK_SCOPE_CYCLE_COUNTER(ChaosRewindAndResim);

				if (Solver.MRewindData->CanRewindToFrame(ResimStep))
				{
					if (Solver.MRewindData->AllowRewindToFrame(ResimStep))
					{
						/** Pauses around the advance of resimulated steps, so this measures rewind and cleanup only. */
						CSV_SCOPED_TIMING_STAT(NetworkPhysics, ResimulationOverhead);

						Solver.SetIsResimming(true);
						Solver.CurrentFrame = ResimStep;

						/** Stock path: the external driver's suppression must not leak into a solver-driven rewind, and only this and BeginExternalResim_Internal can start one. */
						Solver.MRewindData->SetResimDrivenExternally(false);

						CSV_CUSTOM_STAT(NetworkPhysics, ResimulationCount, 1, ECsvCustomStatOp::Accumulate);
						CSV_CUSTOM_STAT(NetworkPhysics, ResimulationDepth, NumResimSteps, ECsvCustomStatOp::Accumulate);

#if CSV_PROFILER_STATS
						// Frames simulated past the newest server state, the lowest number of frames we can resimulate, i.e. the floor of ResimulationDepth
						const int32 LatestTargetFrame = Solver.MRewindData->GetLatestTargetFrame();
						if (LatestTargetFrame > 0)
						{
							CSV_CUSTOM_STAT(NetworkPhysics, ResimulationPredictedFrames, Solver.MRewindData->GetLatestFrame() - LatestTargetFrame, ECsvCustomStatOp::Accumulate);
						}
#endif

#if WITH_CHAOS_VISUAL_DEBUGGER
						const bool bIsCVDTracing = FChaosVisualDebuggerTrace::IsTracing();
						const bool bIsTracingResimDetails = bIsCVDTracing && CVDDC_ResimDetails->IsChannelEnabled();
						if (bIsCVDTracing)
						{
							CVD_TRACE_SOLVER_START_FRAME(FPhysicsSolverBase, Solver);
						}
#endif
						Solver.MRewindData->RewindToFrame(ResimStep);

#if DEBUG_REWIND_DATA
						UE_LOGF(LogChaos, Warning, "CLIENT | PT | ConditionalApplyRewind_Internal | PERFORMING RESIMULATION | Resim From Frame = %d | Num Steps = %d | To Current Frame: %d", ResimStep, NumResimSteps, Solver.CurrentFrame);
#endif

						FPushPhysicsData* ConsumerData = Solver.MarshallingManager.GetConsumerData_Internal();
						TArray<FPushPhysicsData*> RecordedPushData = Solver.MarshallingManager.StealHistory_Internal(NumResimSteps);
						bool bFirst = true;

#if !(UE_BUILD_SHIPPING || UE_BUILD_TEST)
						// Debugging Resim Frame Coalescing
						double DebugResimTimeProjected = 0.0;
						double DebugResimTimeBudget = 0.0;
						int32 DebugFramesCoalesced = 0;
						int32 DebugMaxMultiplierUsed = 1;
#endif

						FResimDebugInfo DebugInfo;
						FDurationTimer ResimTimer(DebugInfo.ResimTime);
						{
							QUICK_SCOPE_CYCLE_COUNTER(ChaosRewindAndResim_Resim);

							const FReal FixedDt = Solver.GetAsyncDeltaTime();

							// Adaptive coalescing: when enabled, frames past the accurate head may be grouped and
							// simulated with a larger dt if the projected resim time exceeds the time budget.
							const bool bCoalescingEnabled = PhysicsReplicationCVars::ResimulationCVars::bEnableAdaptiveCoalescing;
							const int32 AccurateHeadEnd = FMath::Min(ResimStep + FMath::Max(PhysicsReplicationCVars::ResimulationCVars::CoalescingAccurateHeadFrames, 1) - 1, LastStep);
							const int32 MaxCoalesceMultiplier = FMath::Max(PhysicsReplicationCVars::ResimulationCVars::MaxCoalesceMultiplier, 1);
							const uint64 ResimLoopStartCycles = FPlatformTime::Cycles64();
							const uint64 BudgetTotalCycles = static_cast<uint64>(FixedDt * PhysicsReplicationCVars::ResimulationCVars::CoalescingBudgetMultiplier / FPlatformTime::GetSecondsPerCycle64());
							int32 StepsDone = 0;

#if !(UE_BUILD_SHIPPING || UE_BUILD_TEST)
							DebugResimTimeBudget = FPlatformTime::ToSeconds64(BudgetTotalCycles);
#endif

							// Do rollback as necessary
							int32 Step = ResimStep;
							while (Step <= LastStep)
							{
								// Compute adaptive coalescing multiplier
								int32 CoalesceMultiplier = 1;
								if (bCoalescingEnabled && Step > AccurateHeadEnd && StepsDone > 0)
								{
									const uint64 ElapsedCycles = FPlatformTime::Cycles64() - ResimLoopStartCycles;
									const uint64 AvgCyclesPerStep = ElapsedCycles / static_cast<uint64>(StepsDone);
									const int32 RemainingSteps = LastStep - Step + 1;
									const uint64 ProjectedTotalCycles = ElapsedCycles + AvgCyclesPerStep * static_cast<uint64>(RemainingSteps);

									if (BudgetTotalCycles > 0 && ProjectedTotalCycles > BudgetTotalCycles)
									{
										CoalesceMultiplier = FMath::CeilToInt32(static_cast<double>(ProjectedTotalCycles) / static_cast<double>(BudgetTotalCycles));
										CoalesceMultiplier = FMath::Clamp(CoalesceMultiplier, 1, MaxCoalesceMultiplier);
										CoalesceMultiplier = FMath::Min(CoalesceMultiplier, LastStep - Step + 1);
									}

#if !(UE_BUILD_SHIPPING || UE_BUILD_TEST)
									DebugResimTimeProjected = FMath::Max(DebugResimTimeProjected, FPlatformTime::ToSeconds64(ProjectedTotalCycles));
#endif
								}

								const int32 TargetStep = FMath::Min(Step + CoalesceMultiplier - 1, LastStep);
								const int32 ActualMultiplier = TargetStep - Step + 1;

#if !(UE_BUILD_SHIPPING || UE_BUILD_TEST)
								if (ActualMultiplier > 1)
								{
									DebugFramesCoalesced += ActualMultiplier - 1;
									DebugMaxMultiplierUsed = FMath::Max(DebugMaxMultiplierUsed, ActualMultiplier);
								}
#endif

								// Handle skipped frames: process callback lifecycle, dirty proxies and SimCommands, advance counters.
								// Solver.MTime is temporarily advanced per skipped frame so callbacks see the correct Solver.GetSolverTime(),
								// then restored so AdvanceSolver can advance by the full coalesced dt without double-counting.
								const FReal SavedSolverTime = Solver.GetSolverTime();
								const bool bTargetStepHasPushData = (LastStep - TargetStep) < RecordedPushData.Num();
								// Without RewindData optimization, StepNonResimParticles applies the other follower properties only on a frame where the
								// pose changes, so a skipped frame can be the only one that applies them.
								const bool bStepNonResimParticlesOnSkippedFrames = !(bSkipStepNonResimParticlesOnCoalescedFrames
									&& bTargetStepHasPushData
									&& Solver.MRewindData->GetRewindDataOptimization());
								// With the coalesced frame history the step starts from the state of its first frame, so the targets of that frame are
								// its entry point: they are applied before the push data and SimCommands of the merged frames, as in a normal frame.
								const bool bWriteCoalescedFrameHistory = ActualMultiplier > 1 && bTargetStepHasPushData
									&& Solver.MRewindData->WritesCoalescedFrameHistory();
								if (ActualMultiplier > 1)
								{
									Solver.BeginCoalescedDynamics_Internal(ActualMultiplier);
								}
								for (int32 Skip = Step; Skip < TargetStep; ++Skip)
								{
									FPushPhysicsData* SkippedPD = ((LastStep - Skip) < RecordedPushData.Num()) ? RecordedPushData[LastStep - Skip] : nullptr;

									// The SimCommands of a skipped frame run below and can read the followers, so they must see the follower state of
									// that frame. The follower state is absolute, so stepping only this frame is enough.
									bool bSkippedFrameRunsSimCommands = false;
									if (!bStepNonResimParticlesOnSkippedFrames && SkippedPD != nullptr)
									{
										for (const FSimCallbackCommandObject* SimCommand : SkippedPD->SimCommands)
										{
											if (SimCommand != nullptr && SimCommand->ShouldExecute(Skip, /*bIsResim=*/true))
											{
												bSkippedFrameRunsSimCommands = true;
												break;
											}
										}
									}

									if (!bFirst && !Solver.bUseCollisionResimCache && (bStepNonResimParticlesOnSkippedFrames || bSkippedFrameRunsSimCommands))
									{
										Solver.MRewindData->StepNonResimParticles(Skip);
									}

									if (bWriteCoalescedFrameHistory && Skip == Step)
									{
										if (PhysicsReplicationCVars::ResimulationCVars::bApplyTargetsWhileResimulating || bFirst)
										{
											Solver.MRewindData->ApplyTargets(Step, bFirst);
										}

										// Caches the state of the first frame before its push data and SimCommands, like a normal frame.
										Solver.MRewindData->BeginCoalescedStep(Step, TargetStep);
									}

									Solver.SetSolverTime(Solver.GetSolverTime() + FixedDt);

									if (SkippedPD != nullptr)
									{
										Solver.ProcessSkippedFramePushData_Internal(*SkippedPD, Skip);
										Solver.MarshallingManager.FreeDataToHistory_Internal(SkippedPD);
									}

									Solver.CurrentFrame++;
									Solver.MRewindData->SkipFrames(1);
								}
								Solver.SetSolverTime(SavedSolverTime);

								// Now Solver.CurrentFrame == TargetStep, process the target frame normally
#if WITH_CHAOS_VISUAL_DEBUGGER
								if (bIsCVDTracing && !bFirst)
								{
									CVD_TRACE_SOLVER_END_FRAME(FPhysicsSolverBase, Solver);
									CVD_TRACE_SOLVER_START_FRAME(FPhysicsSolverBase, Solver);
								}

								if (bIsTracingResimDetails)
								{
									CVD_SCOPE_TRACE_SOLVER_STEP(CVDDC_ResimDetails, TEXT("Resim Step Start"));
									CVD_TRACE_PARTICLES_SOA(Solver.GetEvolution()->GetParticles(), &Solver.GetEvolution()->GetRigidClustering());
								}
#endif

								if (bTargetStepHasPushData)
								{
									if (!bFirst && !Solver.bUseCollisionResimCache)
									{
										Solver.MRewindData->StepNonResimParticles(TargetStep);
									}

									// With the coalesced frame history the targets of the first frame were applied before the skipped frames.
									if (!bWriteCoalescedFrameHistory && (PhysicsReplicationCVars::ResimulationCVars::bApplyTargetsWhileResimulating || bFirst))
									{
										// Update all the particles having received a target from the server
										Solver.MRewindData->ApplyTargets(TargetStep, bFirst);
									}

									FPushPhysicsData* PushData = RecordedPushData[LastStep - TargetStep];	//push data is sorted as latest first

									// Scale dt and AsyncDt for coalesced frames so the solver and any code
									// calling Solver.GetAsyncDeltaTime() see the actual dt being simulated.
									const FReal OriginalDt = PushData->ExternalDt;

									// A state received for a point inside the first frame: start the resimulation at that point and simulate only the rest of the frame.
									// One resimulation has one start time. On a later frame of the resimulation, a state received inside that frame is used through
									// its target at the frame start, moved back along its velocities: applying it at its own time would need two solver steps for one frame.
									int32 InsideStartStep = 0;
									int32 InsideStartNumSteps = 1;
									const bool bStartInsideFrame = bFirst && ActualMultiplier == 1 && !bWriteCoalescedFrameHistory
										&& Solver.MRewindData->GetResimStartInsideFrame(TargetStep, InsideStartStep, InsideStartNumSteps);

									if (ActualMultiplier > 1)
									{
										PushData->ExternalDt *= ActualMultiplier;
										Solver.SetResimStepDeltaTime_Internal(PushData->ExternalDt);
									}
									else if (bStartInsideFrame)
									{
										PushData->ExternalDt *= static_cast<FReal>(InsideStartNumSteps - InsideStartStep) / static_cast<FReal>(InsideStartNumSteps);
										Solver.SetResimStepDeltaTime_Internal(PushData->ExternalDt);
										// The commands of the push data run before the step sets its length
										Solver.MLastDt = PushData->ExternalDt;
									}

									if (bFirst)
									{
										SCOPED_NAMED_EVENT(ChaosRewindAndResim_ResetCollisions, FColor::Red);
										Solver.MTime = PushData->StartTime;	//not sure if sub-steps have proper StartTime so just do this once and let solver evolve remaining time
										if (bStartInsideFrame)
										{
											Solver.MTime += OriginalDt * static_cast<FReal>(InsideStartStep) / static_cast<FReal>(InsideStartNumSteps);
										}

										Solver.GetEvolution()->ResetCollisions();
									}

									if (bStartInsideFrame)
									{
										Solver.MRewindData->MoveResimStartInsideFrame(TargetStep, InsideStartStep, InsideStartNumSteps, OriginalDt);
									}

									// On rewind, update the spacial acceleration after
									if (bFirst)
									{
										SCOPED_NAMED_EVENT(ChaosRewindAndResim_ComputeSpacialAcceleration, FColor::Red);
										const FReal BoundsExpansion = Solver.GetEvolution()->GetCollisionConstraints().GetDetectorSettings().BoundsExpansion;
										auto ReseedForResim = [this, BoundsExpansion](Chaos::FTransientPBDRigidParticleHandle& Particle)
											{
												// Refresh particle bounds and mark dirty
												if (Particle.HasCollision())
												{
													Particle.UpdateWorldSpaceState(FRigidTransform3(Particle.GetX(), Particle.GetR()), FVec3(BoundsExpansion));
													Solver.GetEvolution()->DirtyParticle(Particle);
												}
											};
										for (Chaos::FTransientPBDRigidParticleHandle& Particle : Solver.GetParticles().GetNonDisabledDynamicView())
										{
											ReseedForResim(Particle);
										}
										for (Chaos::FTransientPBDRigidParticleHandle& Particle : Solver.GetParticles().GetActiveMovingKinematicParticlesView())
										{
											ReseedForResim(Particle);
										}
										Solver.GetEvolution()->ComputeIntermediateSpatialAcceleration();
									}


									Solver.GetEvolution()->SetReset(bFirst);

#if !(UE_BUILD_SHIPPING || UE_BUILD_TEST)
									if (bEnableNetworkPredictionDebug)
									{
										UE_LOGF(LogChaos, Log, "		-> Re-simulating Frame = %d (x%d dt)", TargetStep, ActualMultiplier);
										for (Chaos::FTransientPBDRigidParticleHandle& Handle : Solver.GetParticles().GetNonDisabledDynamicView())
										{
											if (Solver.GetEvolution()->GetIslandManager().GetParticleIsland(Handle.Handle()))
											{
												if (!Handle.IsSleeping())
												{
													UE_LOGF(LogChaos, Log, "Particle Dynamic At Position = %ls | Velocity = %ls | Quaternion = %ls | Omega = %ls | Resim Frame = %d | Sync State = %d | Needs Resim = %d | Unique Idx = %d",
														*Handle.GetX().ToString(), *Handle.GetV().ToString(), *Handle.GetR().ToString(), *Handle.GetW().ToString(),
														Solver.GetEvolution()->GetIslandManager().GetParticleIsland(Handle.Handle())->GetResimFrame(), (uint8)Handle.SyncState(),
														Solver.GetEvolution()->GetIslandManager().GetParticleIsland(Handle.Handle())->NeedsResim(), Handle.UniqueIdx().Idx);
												}
												else
												{
													UE_LOGF(LogChaos, Log, "Particle Sleeping At Position = %ls | Velocity = %ls | Quaternion = %ls | Omega = %ls | Resim Frame = %d | Sync State = %d | Needs Resim = %d | Unique Idx = %d",
														*Handle.GetX().ToString(), *Handle.GetV().ToString(), *Handle.GetR().ToString(), *Handle.GetW().ToString(),
														Solver.GetEvolution()->GetIslandManager().GetParticleIsland(Handle.Handle())->GetResimFrame(), (uint8)Handle.SyncState(),
														Solver.GetEvolution()->GetIslandManager().GetParticleIsland(Handle.Handle())->NeedsResim(), Handle.UniqueIdx().Idx);
												}
											}
										}
									}
#endif
									{
										QUICK_SCOPE_CYCLE_COUNTER(ChaosRewindAndResim_RewindCallback_PreResimStep_Internal);
										Solver.MRewindCallback->PreResimStep_Internal(TargetStep, bFirst);
									}

									// Run the advance but omit the game thread callbacks as we're executing during the physics tick
									FSolverTasksPTOnly ImmediateTask(Solver, PushData);
									//ensure(bSolverHasFrozenGameThreadCallbacks == false);	//We don't support this for resim as it's very expensive and difficult to schedule
#if CSV_PROFILER_STATS
									// Pause ResimulationOverhead so that AdvanceSolver is only counted by its own ResimulationStep stat
									FCsvProfiler::EndStat("ResimulationOverhead", CSV_CATEGORY_INDEX(NetworkPhysics));
#endif
									ImmediateTask.AdvanceSolver();
#if CSV_PROFILER_STATS
									FCsvProfiler::BeginStat("ResimulationOverhead", CSV_CATEGORY_INDEX(NetworkPhysics), "CSV_ResimulationOverhead");
#endif
									if (ActualMultiplier > 1)
									{
										Solver.MRewindData->EndCoalescedStep();
									}
									{
										QUICK_SCOPE_CYCLE_COUNTER(ChaosRewindAndResim_RewindCallback_PostResimStep_Internal);
										Solver.MRewindCallback->PostResimStep_Internal(TargetStep);
									}

									// Restore dt state after the coalesced step. ExternalDt is written back in-place in
									// the history queue (safe because nothing reads it between FreeDataToHistory and here).
									// Solver.MLastDt and AsyncDt are reset to the base fixed dt for the next iteration.
									if (ActualMultiplier > 1 || bStartInsideFrame)
									{
										PushData->ExternalDt = OriginalDt;
										Solver.SetResimStepDeltaTime_Internal(FixedDt);
									}
									Solver.MLastDt = FixedDt;

									bFirst = false;
								}

								if (ActualMultiplier > 1)
								{
									Solver.EndCoalescedDynamics_Internal();
								}
								Step = TargetStep + 1;
								StepsDone++;
							}
						}

						// Clean up after resim. This is where particles are unfrozen if they were frozen due to bubble resim.
						Solver.MRewindData->EndResim();

#if WITH_CHAOS_VISUAL_DEBUGGER
						if (bIsCVDTracing)
						{
							CVD_TRACE_SOLVER_END_FRAME(FPhysicsSolverBase, Solver);
						}
#endif

						Solver.MarshallingManager.SetConsumerData_Internal(ConsumerData);
						Solver.GetEvolution()->GetIslandManager().ResetParticleResimFrame();

						Solver.SetIsResimming(false);
						Solver.GetEvolution()->SetReset(false);

						ResimTimer.Stop();

#if !(UE_BUILD_SHIPPING || UE_BUILD_TEST)
						if (PhysicsReplicationCVars::ResimulationCVars::DebugLogAdaptiveCoalescing == 2 || (PhysicsReplicationCVars::ResimulationCVars::DebugLogAdaptiveCoalescing == 1 && DebugFramesCoalesced > 0))
						{
							UE_LOGF(LogChaos, Log, "Resim adaptive coalescing: %d frames coalesced, max multiplier %dx, resim time %.3fms, resim time projected %.3fms, resim time budget %.3fms",
								DebugFramesCoalesced, DebugMaxMultiplierUsed, DebugInfo.ResimTime * 1000.0, DebugResimTimeProjected * 1000.0, DebugResimTimeBudget * 1000.0);
						}
#endif

						Solver.MRewindCallback->SetResimDebugInfo_Internal(DebugInfo);
					}
				}
#if DEBUG_REWIND_DATA
				else // !CanRewindToFrame
				{
					UE_LOGF(LogChaos, Log, "CLIENT | PT | ConditionalApplyRewind_Internal | Resimulation failed, FRewindData::CanRewindToFrame returned false | Current Frame = %d | Num Steps = %d | Resim Frame = %d | Last Frame = %d | Rewind History Size = %d", Solver.CurrentFrame, NumResimSteps, ResimStep, LastStep, Solver.MarshallingManager.GetNumHistory_Internal());
				}
#endif
			}
		}
	}
}
