// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

// ===================================================================================================================================================================================================================
// Packed mesh render - Test Suite (SceneGraph.PackedMesh.Render)
//
// Batch primitives, bounds, transforms, effective descriptors, detail-mode gating, PSO precache, lifetime.
// Each test builds a transient packed mesh on a detached entity in a Game world (Editor for Visibility).
//
// Tests (57):
// +-------+-------------------------------------------------------------------------------------------------------------+----------------------------------------------------------+-----------+--------------------+
// | Group | Test                                                                                                        | What it verifies                                         | World     | Packed mesh        |
// +-------+-------------------------------------------------------------------------------------------------------------+----------------------------------------------------------+-----------+--------------------+
// | 1     | Wrapper.ReportsThePackedMeshClassAndResolvesAnInlinedAssetAcrossInitialization                              | Inlined wrapper -> resolves same mesh before/after init  | Game      | Builder, inlined   |
// +-------+-------------------------------------------------------------------------------------------------------------+----------------------------------------------------------+-----------+--------------------+
// | 2     | Primitives.RegistersOnePrimitivePerBatch                                                                    | 2 batches -> 2 primitives with proxies, no single iface  | Game      | Builder, transient |
// | 2     | Primitives.ExposesOneStaticMeshInterfacePerBatch                                                            | Cube+sphere batches -> 2 static mesh ifaces              | Game      | Builder, transient |
// | 2     | Primitives.ResolvesTheBatchesInBatchOrder                                                                   | Cube+sphere -> static mesh ifaces follow batch order     | Game      | Builder, transient |
// | 2     | Primitives.IsVisitedOncePerBatchByTheObjectCacheIterator                                                    | Object cache iterator -> each batch primitive once       | Game      | Builder, transient |
// +-------+-------------------------------------------------------------------------------------------------------------+----------------------------------------------------------+-----------+--------------------+
// | 3     | Bounds.EqualTheTransformedPackedMeshBounds                                                                  | Entity moved up 500 -> primitive bounds = shifted bounds | Game      | Builder, transient |
// | 3     | Bounds.RefreshesTheCachedFallbackAfterARebuildInPlaceMadeWhileInTheWorld                                    | Rebuild in world, leave -> fallback bounds are new       | Game      | Builder, transient |
// +-------+-------------------------------------------------------------------------------------------------------------+----------------------------------------------------------+-----------+--------------------+
// | 4     | Transform.MovingTheEntityMovesEveryPrimitiveAndKeepsAProxy                                                  | Move entity -> every primitive follows, proxies kept     | Game      | Builder, transient |
// | 4     | Transform.DrawsEveryPrimitiveWithTheEntitysRenderOffset                                                     | Entity drawn away, transform signal -> primitives follow | Game      | Builder, transient |
// +-------+-------------------------------------------------------------------------------------------------------------+----------------------------------------------------------+-----------+--------------------+
// | 5     | TextureStreaming.ScalesByBothInstanceAndComponentScaleLikeAnEquivalentISM                                   | Instance+component scale -> streaming scale = ISM's      | Game      | Builder, transient |
// | 5     | TextureStreaming.FollowsARebuildThatChangesTheBakedInstanceScales                                           | Visual refresh keeps scale; rebuild at 4x -> scale 4     | Game      | Builder, transient |
// +-------+-------------------------------------------------------------------------------------------------------------+----------------------------------------------------------+-----------+--------------------+
// | 6     | NetMode.CreatesRenderStatesEverywhereExceptDedicatedServers                                                 | Net modes -> render states except dedicated server       | None      | N/A                |
// +-------+-------------------------------------------------------------------------------------------------------------+----------------------------------------------------------+-----------+--------------------+
// | 7     | EffectiveDescriptor.KeepsTheBatchValueWhileTheComponentPropertyIsAtItsClassDefault                          | Component at default -> batch shadow/priority win        | Game      | Builder, transient |
// | 7     | EffectiveDescriptor.KeepsTheInstanceCullDistancesOffTheBatchPrimitive                                       | Instance cull distances -> no primitive-wide limits      | Game      | Builder, transient |
// | 7     | EffectiveDescriptor.LetsAChangedComponentPropertyOverrideEveryBatch                                         | CastShadow off on component -> overrides batches         | Game      | Builder, transient |
// | 7     | EffectiveDescriptor.AndsTheRuntimeGates                                                                     | Component/batch visible+hidden -> ANDed effective gates  | Game      | Builder, transient |
// | 7     | EffectiveDescriptor.MarksOnlyBatchesWhoseEffectiveValuesChanged                                             | Shadow off on component -> only casting batch dirty      | Game      | Builder, transient |
// | 7     | EffectiveDescriptor.LetsAChangedVisibleInRayTracingOverrideEveryBatch                                       | VisibleInRayTracing off on component -> batch untraced   | Game      | Builder, transient |
// | 7     | EffectiveDescriptor.TakesEveryBatchOutOfRayTracingWhenTheComponentLeavesIt                                  | VisibleInRayTracing off -> batches dirty, desc untraced  | Game      | Builder, transient |
// | 7     | EffectiveDescriptor.TightensTheBatchInstanceCullDistancesToTheComponentMaxDrawDistance                      | Limit tightens batch end; NeverDistanceCull clears it    | Game      | Builder, transient |
// | 7     | EffectiveDescriptor.SaturatesAnOutOfRangeComponentMaxDrawDistance                                           | Huge -> end MAX_int32; negative, NaN -> no limit         | Game      | Builder, transient |
// | 7     | EffectiveDescriptor.RendersABatchBakedFromUntouchedPartsAsAnUntouchedMeshComponentRendersItsMesh            | Untouched parts -> batch renders as plain mesh_component | Game      | Builder, transient |
// | 7     | EffectiveDescriptor.RendersABatchBakedFromAnEditedPartAsThatPartRendersItsMesh                              | Part contact on, shadow off -> batch keeps both          | Game      | Builder, transient |
// +-------+-------------------------------------------------------------------------------------------------------------+----------------------------------------------------------+-----------+--------------------+
// | 8     | Visibility.DrawsAVisibleBatchInTheEditor                                                                    | Visible batch -> proxy drawn in game and editor          | Editor    | Builder, transient |
// | 8     | Visibility.HidesABatchAuthoredInvisibleInTheEditorToo                                                       | Invisible batch -> not drawn in game nor editor          | Editor    | Builder, transient |
// +-------+-------------------------------------------------------------------------------------------------------------+----------------------------------------------------------+-----------+--------------------+
// | 9     | EditorRenderState.AppliesSelectionAndLevelInstanceEditingStateToEveryBatchAndToOnesCreatedByARebuildInPlace | Select+LI tint -> all batches, also after rebuild        | Game      | Builder, transient |
// | 9     | EditorRenderState.ForwardsTheMeshDrawCommandStatsCategoryToEveryBatchAndToOnesCreatedByARebuildInPlace      | Draw stats category -> all batches, also after rebuild   | Game      | Builder, transient |
// +-------+-------------------------------------------------------------------------------------------------------------+----------------------------------------------------------+-----------+--------------------+
// | 10    | Ticking.AdvancesGFrameCounterOnceForEachRequestedFrame                                                      | TickWorld 3 frames -> GFrameCounter +3                   | Game      | N/A                |
// +-------+-------------------------------------------------------------------------------------------------------------+----------------------------------------------------------+-----------+--------------------+
// | 11    | DetailMode.CreatesTheProxyOfAGatedBatchWhenScalabilityRises                                                 | High batch at Low -> no proxy; raise to Epic -> proxy    | Game      | Builder, transient |
// | 11    | DetailMode.DropsTheProxyWhenScalabilityFallsAndRestoresItWhenItRisesAgain                                   | Epic -> Low -> Epic -> proxy dropped then restored       | Game      | Builder, transient |
// | 11    | DetailMode.FollowsTheComponentDetailModeWhileTheComponentStaysInTheWorld                                    | Component mode Medium at Medium -> batch gets proxy      | Game      | Builder, transient |
// | 11    | DetailMode.FollowsTheComponentDetailModeWhenTheComponentReentersTheWorld                                    | Component Epic then Medium -> re-enters, proxy back      | Game      | Builder, transient |
// | 11    | DetailMode.KeepsTheBodiesOfAComponentRegisteredBelowItsOwnDetailMode                                        | Component High at Low -> no proxy, 3 bodies kept         | Game      | Builder, transient |
// | 11    | DetailMode.KeepsTheBodiesOfAComponentRegisteredBelowItsOwnDetailModeOnADedicatedServer                      | Dedicated server, High at Low -> 0 prims, 3 bodies       | Game (DS) | Builder, transient |
// | 11    | DetailMode.KeepsTheBodiesWhileScalabilityFallsBelowTheComponentDetailModeAndRisesAgain                      | Epic -> Low -> Epic -> proxy toggles, bodies kept        | Game      | Builder, transient |
// | 11    | DetailMode.KeepsTheBodiesWhenTheComponentDetailModeRisesAboveScalability                                    | Component set Epic at Medium -> proxy gone, bodies kept  | Game      | Builder, transient |
// | 11    | DetailMode.RemovesTheBodiesOfAComponentGatedOutOfRenderingWhileItIsDisabled                                 | Disable -> bodies removed; Enable -> 3 bodies back       | Game      | Builder, transient |
// | 11    | DetailMode.RecreatesTheBodiesOfAComponentGatedOutOfRenderingWhenItsPackedMeshIsRebuiltInPlace               | Gated component, rebuild in place -> new body only       | Game      | Builder, transient |
// | 11    | DetailMode.CreatesTheBodiesOfAComponentGatedOutOfRenderingWhosePartCompilesAtRegistration                   | Part compiling at register -> body made after compile    | Game      | Builder, transient |
// | 11    | DetailMode.RebuildsTheBodyOfAComponentGatedOutOfRenderingWhenItsPartIsEditedAfterRegistration               | Part rescaled after register -> body grows               | Game      | Builder, transient |
// | 11    | DetailMode.LeavesTheCollisionOfAStaticMeshComponentToItsRigidBodyAsTheControl                               | Plain static mesh gated -> no proxy, still collides      | Game      | N/A                |
// | 11    | DetailMode.RestoresTheWorldDetailModeCVarsValueAndPriorityExactly                                           | Set then restore r.DetailMode -> value+priority back     | Game      | N/A                |
// +-------+-------------------------------------------------------------------------------------------------------------+----------------------------------------------------------+-----------+--------------------+
// | 12    | Overlay.UploadsPerInstanceCustomDataWhenTheOverlayIsItsOnlyReader                                           | Overlay reads custom data -> uploaded, overlay in mats   | Game      | Builder, transient |
// +-------+-------------------------------------------------------------------------------------------------------------+----------------------------------------------------------+-----------+--------------------+
// | 13    | PSOPrecache.RequestsEverySlotMaterialAndTheOverlayWithTheBatchFlags                                         | 3 slots+overlay -> 4 requests with batch PSO flags       | Game      | Builder, transient |
// | 13    | PSOPrecache.PrecachesForTheProxyANaniteMeshCreatesWhenCollectedBeforeTheSceneAdd                            | Nanite part, collect pre-add -> proxy's vertex factory   | Game      | Builder, transient |
// +-------+-------------------------------------------------------------------------------------------------------------+----------------------------------------------------------+-----------+--------------------+
// | 14    | Lifetime.UninitializesManyPackedMeshEntitiesInOneFrameWithoutARenderFlush                                   | 16 entities shut down, RT held -> 0 flushes, retired     | Game      | Builder, transient |
// | 14    | Lifetime.FreesRetiredStatesAfterTheWorldAndTheirComponentsAreGone                                           | World destroyed -> retired states outlive, then freed    | Game      | Builder, transient |
// | 14    | Lifetime.FreesEveryRetiredStateOnModuleShutdown                                                             | ReleaseAll with RT held -> all retired states freed      | Game      | Builder, transient |
// | 14    | Lifetime.FreesTheStatesItDropsAfterModuleShutdownInsteadOfRetiringThem                                      | Shut down, then entities with RT held -> none retired    | Game      | Builder, transient |
// | 14    | Lifetime.KeepsABatchWhosePSOPrecacheIsStillDeferredAndFreesItOnTheNextFrameOnceItRan                        | PSO dispatch pending -> retired kept; next tick frees    | Game      | Builder, transient |
// | 14    | Lifetime.LetsARetiredStateRunItsDeferredPSOPrecacheOnceItsImplementationIsFreed                             | Retired, impl freed, precache runs -> no stale read      | Game      | Builder, transient |
// | 14    | Lifetime.RetiresEvenABatchNothingElseCanReachInTheEditor                                                    | Never in scene, shut down -> retired; next tick frees    | Game      | Builder, transient |
// | 14    | Lifetime.TakesRetiredStatesOutOfTheObjectCache                                                              | Retired batches -> removed from static mesh obj cache    | Game      | Builder, transient |
// | 14    | Lifetime.DropsItsRefreshSubscriptionFromAPackedMeshMarkedAsGarbage                                          | Garbage packed mesh, uninitialize -> refresh unbound     | Game      | Builder, transient |
// +-------+-------------------------------------------------------------------------------------------------------------+----------------------------------------------------------+-----------+--------------------+
// | 15    | ComponentRules.CoexistsWithOtherComponentsAndRefusesASecondMeshComponent                                    | Add 2nd mesh component -> refused, count stays 2         | Game      | Builder, transient |
// +-------+-------------------------------------------------------------------------------------------------------------+----------------------------------------------------------+-----------+--------------------+
// | 16    | CustomPrimitiveData.DeliversAFlushedWriteToTheProxyOfEveryBatch                                             | CPD written and flushed -> every batch proxy has it      | Game      | Builder, transient |
// +-------+-------------------------------------------------------------------------------------------------------------+----------------------------------------------------------+-----------+--------------------+
// | 17    | NaniteOverride.UploadsPerInstanceCustomDataWhenTheNaniteOverrideIsItsOnlyReader                             | Nanite override reads custom data -> uploaded, mats, PSO | Game      | Builder, transient |
// +-------+-------------------------------------------------------------------------------------------------------------+----------------------------------------------------------+-----------+--------------------+
//
// ===================================================================================================================================================================================================================

#include "Assets/AssetTypes.h"
#include "Bounded.h"
#include "Components/ComponentInterfaceIterator.h"
#include "Components/ComponentInterfaces.h"
#include "Components/SceneComponent.h"
#include "Containers/Ticker.h"
#include "Delegates/IDelegateInstance.h"
#include "Engine/EngineBaseTypes.h"
#include "Engine/EngineTypes.h"
#include "Engine/HitResult.h"
#include "Engine/InstancedStaticMesh.h"
#include "Engine/StaticMesh.h"
#include "Engine/World.h"
#include "Entity.h"
#include "EntityTestUtils.h"
#include "EntityTypes.h"
#include "ExecutionManager.h"
#include "HAL/Event.h"
#include "HAL/IConsoleManager.h"
#include "HAL/PlatformProcess.h"
#include "InstanceDataSceneProxy.h"
#include "InstancedStaticMeshSceneProxyDesc.h"
#include "LocalVertexFactory.h"
#include "MaterialCachedData.h"
#include "MaterialDomain.h"
#include "Materials/Material.h"
#include "Materials/MaterialBuildData.h"
#include "Materials/MaterialInterface.h"
#include "Materials/MaterialOverrideNanite.h"
#include "Math/NumericLimits.h"
#include "PackedMesh.h"
#include "ISMPartition/ISMComponentDescriptor.h"
#include "PackedMeshBuilder.h"
#include "PackedMeshEffectiveDescriptor.h"
#include "PackedMeshRetiredRenderStates.h"
#include "PackedMeshTestHelpers.h"
#include "MeshEntityComponent.h"
#include "MeshEntityComponentImpl.h"
#include "Misc/AutomationTest.h"
#include "Misc/CoreMiscDefines.h"
#include "Misc/Optional.h"
#include "Misc/ScopeExit.h"
#include "Misc/Timespan.h"
#include "NaniteSceneProxy.h"
#include "NaniteVertexFactory.h"
#include "ObjectCacheContext.h"
#include "Physics/EntityComponentChaosData.h"
#include "PhysicsEngine/PhysicsBodyInstanceOwnerInterface.h"
#include "PrimitiveSceneProxy.h"
#include "PSOPrecache.h"
#include "RenderingThread.h"
#include "RenderUtils.h"
#include "RHICommandList.h"
#include "Scalability.h"
#include "SceneInterface.h"
#include "SceneTypes.h"
#include "StateStream/StateStreamGameInterface.h"
#include "StaticMeshCompiler.h"
#include "TransformEntityComponent.h"
#include "UObject/Class.h"
#include "UObject/UnrealType.h"
#include "UObject/WeakObjectPtrTemplates.h"
#include "VersePackedMesh.h"
#include "VerseVM/VVMNames.h"

#include <atomic>
#include <limits>

#if WITH_EDITOR
#include "Engine/StaticMeshSourceData.h"
#include "Materials/MaterialExpression.h"
#include "StaticMeshEditorData.h"
#endif

#if WITH_AUTOMATION_WORKER && WITH_EDITOR

namespace FPackedMeshRenderTests
{
	/**
	 * Holds the rendering thread on a command, so the primitive removals queued meanwhile stay pending, as they do when
	 * entity streaming unloads a cell while the rendering thread still works on the previous frame. Counts the render
	 * flushes made while it exists: a flush opens the gate, so it never deadlocks on it, and the gate closes again behind
	 * the flush, so every flush counts as the stall it would be in a game. Opens on destruction, which the early return of
	 * a failed assertion reaches too. Without a rendering thread, commands run inline and nothing is held.
	 */
	class FRenderingThreadGate
	{
	public:
		FRenderingThreadGate()
			: Event(FPlatformProcess::GetSynchEventFromPool(/*bIsManualReset=*/true))
		{
			FlushStartHandle = FCoreRenderDelegates::OnFlushRenderingCommandsStart.AddRaw(this, &FRenderingThreadGate::OnFlushStart);
			FlushEndHandle = FCoreRenderDelegates::OnFlushRenderingCommandsEnd.AddRaw(this, &FRenderingThreadGate::Hold);
			Hold();
		}

		~FRenderingThreadGate()
		{
			FCoreRenderDelegates::OnFlushRenderingCommandsStart.Remove(FlushStartHandle);
			FCoreRenderDelegates::OnFlushRenderingCommandsEnd.Remove(FlushEndHandle);
			Open();
			// The held command must be done with the event before it goes back to the pool.
			FlushRenderingCommands();
			FPlatformProcess::ReturnSynchEventToPool(Event);
		}

		UE_NONCOPYABLE(FRenderingThreadGate);

		/** True while the rendering thread waits on the gate; false again once Open() releases it, or once its bounded wait times out on its own. */
		bool IsHeld() const
		{
			return bHeld.load(std::memory_order_acquire);
		}

		int32 GetNumFlushes() const
		{
			return NumFlushes;
		}

		void Open()
		{
			Event->Trigger();
			bHeld.store(false, std::memory_order_release);
		}

	private:
		void Hold()
		{
			if (!GIsThreadedRendering)
			{
				return;
			}

			// Called at construction and at the end of a flush, when no command is waiting on the event anymore.
			Event->Reset();
			FEvent* HeldEvent = Event;
			// The destructor triggers Event and flushes the rendering thread before the gate goes away, so this
			// command always finishes, and any write it makes to HeldFlag, while the gate it points into is still alive.
			std::atomic<bool>* HeldFlag = &bHeld;
			ENQUEUE_RENDER_COMMAND(PackedMeshTestsHoldRenderingThread)([HeldEvent, HeldFlag](FRHICommandListImmediate&)
			{
				// Bounded, so a test that never opens the gate stalls instead of hanging. A timeout that elapses on
				// its own, rather than through Open(), clears the flag itself so IsHeld() does not keep reporting a
				// hold the rendering thread has already given up on.
				if (!HeldEvent->Wait(FTimespan::FromSeconds(10.0)))
				{
					HeldFlag->store(false, std::memory_order_release);
				}
			});
			bHeld.store(true, std::memory_order_release);
		}

		void OnFlushStart()
		{
			++NumFlushes;
			Open();
		}

		FEvent* Event = nullptr;
		FDelegateHandle FlushStartHandle;
		FDelegateHandle FlushEndHandle;
		int32 NumFlushes = 0;
		std::atomic<bool> bHeld = false;
	};

	BEGIN_DEFINE_SPEC(FPackedMeshRenderSpec, "SceneGraph.PackedMesh.Render", EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::EngineFilter)
		TUniquePtr<FEntityTestHelpers::FEntityTestContext> TestContext;
		TUniquePtr<FEntityTestHelpers::FScopedAsyncStaticMeshCompilation> AsyncCompilation;
		UWorld* World = nullptr;
		verse::entity* Entity = nullptr;
		UStaticMesh* CubeMesh = nullptr;
		UStaticMesh* SphereMesh = nullptr;

		/** r.DetailMode's value and priority as they were before the first SetWorldDetailMode of the current spec; RestoreWorldDetailMode puts both back. */
		TOptional<int32> SavedWorldDetailMode;
		TOptional<EConsoleVariableFlags> SavedWorldDetailModeFlags;

		/**
		 * Writes r.DetailMode at SetByCode, high enough a priority that the write is not rejected by whatever
		 * currently holds the CVar, then broadcasts the scalability change, which is what re-gates mesh components.
		 * RestoreWorldDetailMode() undoes both the value and the priority this raises it to.
		 */
		void SetWorldDetailMode(int32 DetailMode)
		{
			IConsoleVariable* DetailModeCVar = IConsoleManager::Get().FindConsoleVariable(TEXT("r.DetailMode"));
			if (!SavedWorldDetailMode.IsSet())
			{
				SavedWorldDetailMode = DetailModeCVar->GetInt();
				SavedWorldDetailModeFlags = DetailModeCVar->GetFlags();
			}
			DetailModeCVar->Set(DetailMode, ECVF_SetByCode);
			ensureAlwaysMsgf(DetailModeCVar->GetInt() == DetailMode, TEXT("r.DetailMode kept its previous value: a higher-priority override is blocking this test."));
			Scalability::OnScalabilitySettingsChanged.Broadcast(Scalability::GetQualityLevels());
		}

		/** Puts r.DetailMode's value and priority back to what SetWorldDetailMode first found, so its SetByCode override does not outlive the test. */
		void RestoreWorldDetailMode()
		{
			if (!SavedWorldDetailMode.IsSet())
			{
				return;
			}
			// Setting the saved value back at SetByCode would leave the code tier of the CVar's history holding it, which a
			// later Unset of any tier falls back to. Unsetting the code tier lets value and priority fall back through the
			// history instead; that tier holds a single value, so the one it had before is put back.
			IConsoleVariable* DetailModeCVar = IConsoleManager::Get().FindConsoleVariable(TEXT("r.DetailMode"));
			DetailModeCVar->Unset(ECVF_SetByCode);
			if ((SavedWorldDetailModeFlags.GetValue() & ECVF_SetByMask) == ECVF_SetByCode)
			{
				DetailModeCVar->Set(SavedWorldDetailMode.GetValue(), ECVF_SetByCode);
			}
			ensureAlwaysMsgf(DetailModeCVar->GetInt() == SavedWorldDetailMode.GetValue() && DetailModeCVar->GetFlags() == SavedWorldDetailModeFlags.GetValue(), TEXT("r.DetailMode was not restored to its original value and priority."));
			Scalability::OnScalabilitySettingsChanged.Broadcast(Scalability::GetQualityLevels());
			SavedWorldDetailMode.Reset();
			SavedWorldDetailModeFlags.Reset();
		}

		/** NumCubes cube instances along +X and NumSpheres sphere instances along +Y, outered to Outer. */
		UPackedMesh* BuildPackedMesh(UObject* Outer, int32 NumCubes, int32 NumSpheres)
		{
			FPackedMeshBuildInput Input;
			for (int32 Index = 0; Index < NumCubes; ++Index)
			{
				FPackedMeshBuildInput::FInstance& Instance = Input.Instances.AddDefaulted_GetRef();
				Instance.Mesh = CubeMesh;
				Instance.Transform = FTransform(FQuat::Identity, FVector(200.0 * Index, 0.0, 0.0));
			}
			for (int32 Index = 0; Index < NumSpheres; ++Index)
			{
				FPackedMeshBuildInput::FInstance& Instance = Input.Instances.AddDefaulted_GetRef();
				Instance.Mesh = SphereMesh;
				Instance.Transform = FTransform(FQuat::Identity, FVector(0.0, 200.0 * Index, 0.0));
			}
			return FPackedMeshBuilder::Build(Input, (Outer != nullptr && Outer->IsA<UPackage>()) ? Outer : GetTransientPackage());
		}

		/**
		 * Adds a transform component and a mesh component pointing at PackedMesh to the fixture entity: by reference when the
		 * entity outers PackedMesh, as producers hold an inlined packed mesh, and by path otherwise.
		 */
		verse::mesh_component* AttachMeshComponent(UPackedMesh* PackedMesh)
		{
			if (PackedMesh == nullptr)
			{
				AddError(TEXT("AttachMeshComponent was given a null packed mesh, so the build that produced it failed"));
				return nullptr;
			}

			verse::transform_component* TransformComponent = NewObject<verse::transform_component>(Entity, NAME_None, RF_Transient);
			verse::mesh_component* MeshComponent = NewObject<verse::mesh_component>(Entity, NAME_None, RF_Transient);
			verse::packed_mesh* Wrapper = NewObject<verse::packed_mesh>(MeshComponent, NAME_None, RF_Transient);
			Wrapper->SetAssetPath(PackedMesh->GetPathName());
			MeshComponent->Mesh.Init(Wrapper, MeshComponent);

			TArray<TNotNull<verse::component*>, TInlineAllocator<2>> Components;
			Components.Add(TransformComponent);
			Components.Add(MeshComponent);
			Entity->AddComponentsNative(Components);
			return MeshComponent;
		}

		/**
		 * Detached entity with a transform component and a mesh component pointing at a fresh packed mesh.
		 * The packed mesh is outered to the world rather than to the entity: entity::Initialize reparents the
		 * entity under the simulation entity, which would leave the wrapper holding a stale asset path.
		 */
		verse::mesh_component* MakePackedMeshEntity(int32 NumCubes, int32 NumSpheres, UPackedMesh*& OutPackedMesh)
		{
			Entity = NewObject<verse::entity>(World, NAME_None, RF_Transient);
			OutPackedMesh = BuildPackedMesh(World, NumCubes, NumSpheres);
			return AttachMeshComponent(OutPackedMesh);
		}

		/** Two cube batches that differ only in the descriptor's shadow flag: the instance at x=0 casts, the one at x=500 does not. */
		verse::mesh_component* MakeShadowBatchesEntity(UPackedMesh*& OutPackedMesh)
		{
			Entity = NewObject<verse::entity>(World, NAME_None, RF_Transient);
			FPackedMeshBuildInput Input;
			FPackedMeshBuildInput::FInstance& Casting = Input.Instances.AddDefaulted_GetRef();
			Casting.Mesh = CubeMesh;
			Casting.Transform = FTransform(FQuat::Identity, FVector(0.0, 0.0, 0.0));
			FPackedMeshBuildInput::FInstance& NotCasting = Input.Instances.AddDefaulted_GetRef();
			NotCasting.Mesh = CubeMesh;
			NotCasting.Transform = FTransform(FQuat::Identity, FVector(500.0, 0.0, 0.0));
			FSoftISMComponentDescriptor NotCastingDescriptor = FPackedMeshBuildInput::MakeDefaultDescriptor();
			NotCastingDescriptor.bCastShadow = false;
			NotCasting.DescriptorIndex = Input.AddDescriptor(NotCastingDescriptor);
			OutPackedMesh = FPackedMeshBuilder::Build(Input, GetTransientPackage());
			return AttachMeshComponent(OutPackedMesh);
		}

		/** One batch of two Mesh instances authored with Descriptor, each carrying NumCustomDataFloats custom data floats. */
		verse::mesh_component* MakeSingleBatchEntity(UStaticMesh* Mesh, const FSoftISMComponentDescriptor& Descriptor, int32 NumCustomDataFloats, UPackedMesh*& OutPackedMesh)
		{
			Entity = NewObject<verse::entity>(World, NAME_None, RF_Transient);
			FPackedMeshBuildInput Input;
			// Both instances share the same authored descriptor, so it is added to the table once rather than
			// once per instance.
			const int32 DescriptorIndex = Input.AddDescriptor(Descriptor);
			for (int32 Index = 0; Index < 2; ++Index)
			{
				FPackedMeshBuildInput::FInstance& Instance = Input.Instances.AddDefaulted_GetRef();
				Instance.Mesh = Mesh;
				Instance.Transform = FTransform(FQuat::Identity, FVector(200.0 * Index, 0.0, 0.0));
				Instance.DescriptorIndex = DescriptorIndex;
				Instance.CustomData.Init(static_cast<float>(Index + 1), NumCustomDataFloats);
			}
			OutPackedMesh = FPackedMeshBuilder::Build(Input, GetTransientPackage());
			return AttachMeshComponent(OutPackedMesh);
		}

		/**
		 * Transient material whose one notable trait is reading per-instance custom data. The expression class is not
		 * exported from Engine, so it is found by name; the cached expression data it fills is all a batch reads.
		 */
		UMaterial* MakePerInstanceCustomDataMaterial()
		{
			UClass* ExpressionClass = FindObject<UClass>(nullptr, TEXT("/Script/Engine.MaterialExpressionPerInstanceCustomData"));
			if (ExpressionClass == nullptr)
			{
				return nullptr;
			}

			UMaterial* Material = NewObject<UMaterial>(World, NAME_None, RF_Transient);
			// Set up front: drawing on instances would otherwise flip the usage flag and recompile the material's shaders.
			Material->SetUsageByFlag(MATUSAGE_InstancedStaticMeshes, true);
			Material->GetPartial<FMaterialBuildData>().GetExpressionCollection().AddExpression(NewObject<UMaterialExpression>(Material, ExpressionClass, NAME_None, RF_Transient));
			Material->UpdateCachedExpressionData();
			return Material;
		}

		/** Vertex factory the proxy draws with: Nanite's, else the instanced one where the platform keeps it, else the local one. */
		const FVertexFactoryType* GetProxyVertexFactoryType(const FPrimitiveSceneProxy& Proxy) const
		{
			if (Proxy.IsNaniteMesh())
			{
				return &FNaniteVertexFactory::StaticType;
			}
			return DoesPlatformUseInstancedStaticMeshVertexFactory(World->Scene->GetShaderPlatform()) ? &FInstancedStaticMeshVertexFactory::StaticType : &FLocalVertexFactory::StaticType;
		}

		/** Scene proxy of the first primitive the mesh component registers. */
		const FPrimitiveSceneProxy* GetFirstSceneProxy(verse::mesh_component& MeshComponent)
		{
			const FPrimitiveSceneProxy* Proxy = nullptr;
			UE::PackedMeshTests::ForEachPrimitive(MeshComponent, [&Proxy](IPrimitiveComponent& Primitive)
			{
				if (Proxy == nullptr)
				{
					Proxy = Primitive.GetSceneProxy();
				}
			});
			return Proxy;
		}

		void AddToScene()
		{
			FEntityAutomationAccess::NotifyInitialize(Entity, World);
			FEntityAutomationAccess::NotifyAddedToScene(Entity, World);
		}

		/** NumEntities detached entities drawing PackedMesh, each added to the scene, with every primitive add processed by the rendering thread. */
		TArray<UE::PackedMeshTests::FPackedMeshEntity> AddPackedMeshEntitiesToScene(UPackedMesh* PackedMesh, int32 NumEntities)
		{
			TArray<UE::PackedMeshTests::FPackedMeshEntity> Subjects;
			for (int32 Index = 0; Index < NumEntities; ++Index)
			{
				UE::PackedMeshTests::FPackedMeshEntity& Subject = Subjects.Add_GetRef(UE::PackedMeshTests::MakePackedMeshEntity(*World, PackedMesh));
				if (Subject.MeshComponent == nullptr)
				{
					break;
				}
				UE::PackedMeshTests::AddToScene(Subject, *World);
			}
			UE::PackedMeshTests::TickWorld(*World, 1);
			FlushRenderingCommands();
			return Subjects;
		}

		/**
		 * Ticks, then waits for the rendering thread: a proxy setting changed from the game thread is applied by an enqueued
		 * render command, and a tick does not wait for it.
		 */
		void TickWorldAndFlushRenderingCommands(int32 NumFrames)
		{
			UE::PackedMeshTests::TickWorld(*World, NumFrames);
			FlushRenderingCommands();
		}

		/** Number of primitives the mesh component currently registers with the scene. */
		int32 CountPrimitives(verse::mesh_component& MeshComponent)
		{
			int32 Count = 0;
			UE::PackedMeshTests::ForEachPrimitive(MeshComponent, [&Count](IPrimitiveComponent&)
			{
				++Count;
			});
			return Count;
		}

		/** Number of primitives whose scene proxy satisfies Predicate. */
		int32 CountPrimitivesWhere(verse::mesh_component& MeshComponent, TFunctionRef<bool(const FPrimitiveSceneProxy&)> Predicate)
		{
			int32 Count = 0;
			UE::PackedMeshTests::ForEachPrimitive(MeshComponent, [&Count, &Predicate](IPrimitiveComponent& Primitive)
			{
				const FPrimitiveSceneProxy* Proxy = Primitive.GetSceneProxy();
				if (Proxy != nullptr && Predicate(*Proxy))
				{
					++Count;
				}
			});
			return Count;
		}

		/** Adds a transform component and a mesh component drawing Mesh as a plain static mesh to a fresh fixture entity. */
		verse::mesh_component* MakeStaticMeshEntity(UStaticMesh* Mesh)
		{
			Entity = NewObject<verse::entity>(World, NAME_None, RF_Transient);
			verse::transform_component* TransformComponent = NewObject<verse::transform_component>(Entity, NAME_None, RF_Transient);
			verse::mesh_component* MeshComponent = NewObject<verse::mesh_component>(Entity, NAME_None, RF_Transient);
			verse::mesh* Wrapper = NewObject<verse::mesh>(MeshComponent, NAME_None, RF_Transient);
			Wrapper->SetAssetPath(Mesh->GetPathName());
			MeshComponent->Mesh.Init(Wrapper, MeshComponent);

			TArray<TNotNull<verse::component*>, TInlineAllocator<2>> Components;
			Components.Add(TransformComponent);
			Components.Add(MeshComponent);
			Entity->AddComponentsNative(Components);
			return MeshComponent;
		}

		/** Whether a sweep straight down through XY hits a body that resolves to MeshComponent. */
		bool IsHitAt(verse::mesh_component& MeshComponent, const FVector2D& XY)
		{
			FHitResult Hit;
			return UE::PackedMeshTests::SweepDownAt(*World, XY, Hit) && FEntityComponentChaosData::GetEntityComponentFromHitResult(Hit) == &MeshComponent;
		}

		/** Bodies of the packed mesh batch a sweep straight down through XY hits; 0 when it hits nothing. */
		int32 CountBatchBodiesAt(const FVector2D& XY)
		{
			FHitResult Hit;
			if (!UE::PackedMeshTests::SweepDownAt(*World, XY, Hit))
			{
				return 0;
			}
			const IPhysicsBodyInstanceOwner* Owner = IPhysicsBodyInstanceOwner::GetPhysicsBodyInstanceOwnerFromHitResult(Hit, /*bPreferComponent=*/false);
			return Owner != nullptr ? Owner->GetAllPhysicsObjects().Num() : 0;
		}

	END_DEFINE_SPEC(FPackedMeshRenderSpec)

	void FPackedMeshRenderSpec::Define()
	{
		BeforeEach([this]()
		{
			// Specs that watch a part compile in flight need static mesh compilation to be asynchronous.
			AsyncCompilation = MakeUnique<FEntityTestHelpers::FScopedAsyncStaticMeshCompilation>();
			if (!AsyncCompilation->IsActive())
			{
				AddInfo(TEXT("Static mesh compilation cannot run asynchronously here, so specs that observe a compile in flight cannot hold"));
			}
			TestContext = MakeUnique<FEntityTestHelpers::FEntityTestContext>(EWorldType::Game);
			World = TestContext->TestWorld;
			CubeMesh = LoadObject<UStaticMesh>(nullptr, TEXT("/Engine/BasicShapes/Cube.Cube"));
			SphereMesh = LoadObject<UStaticMesh>(nullptr, TEXT("/Engine/BasicShapes/Sphere.Sphere"));
			UE::SceneGraphUtil::SetIsTestingRuntimeFlow(true);
		});

		AfterEach([this]()
		{
			if (Entity != nullptr)
			{
				FEntityTestHelpers::RemoveTedsEntityData(Entity);
				FEntityAutomationAccess::Shutdown(Entity, World);
				Entity = nullptr;
			}
			RestoreWorldDetailMode();
			UE::SceneGraphUtil::SetIsTestingRuntimeFlow(false);
			World = nullptr;
			TestContext.Reset();
			AsyncCompilation.Reset();
		});

		Describe("Wrapper", [this]()
		{
			It("ReportsThePackedMeshClassAndResolvesAStandaloneAssetAcrossInitialization", [this]()
			{
				// The state producers create: the packed mesh lives in its own package and the wrapper holds its asset path,
				// so it keeps resolving after initializing re-outers the detached entity under the simulation entity.
				Entity = NewObject<verse::entity>(World, NAME_None, RF_Transient);
				UPackedMesh* PackedMesh = BuildPackedMesh(GetTransientPackage(), 2, 0);
				ENTITY_TEST_NOT_NULL(TEXT("Packed mesh built"), PackedMesh);
				verse::mesh_component* MeshComponent = AttachMeshComponent(PackedMesh);
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), MeshComponent);

				verse::packed_mesh* Wrapper = Cast<verse::packed_mesh>(MeshComponent->Mesh.Get().Get());
				ENTITY_TEST_NOT_NULL(TEXT("Mesh holds a packed_mesh"), Wrapper);
				ENTITY_TEST_TRUE(TEXT("Static class is UPackedMesh"), Wrapper->GetAssetStaticClass() == UPackedMesh::StaticClass());
				ENTITY_TEST_NULL(TEXT("The wrapper holds no inlined packed mesh"), Wrapper->GetInlinedPackedMesh());
				ENTITY_TEST_EQUAL(TEXT("The wrapper records the standalone packed mesh path"), FSoftObjectPath(PackedMesh), Wrapper->GetSoftObjectPath());
				ENTITY_TEST_TRUE(TEXT("Asset resolves to the standalone packed mesh before initialization"), MeshComponent->GetUEAsset() == PackedMesh);

				AddToScene();
				ENTITY_TEST_TRUE(TEXT("Asset still resolves to the standalone packed mesh once initialized and in the scene"), MeshComponent->GetUEAsset() == PackedMesh);
				ENTITY_TEST_EQUAL(TEXT("One primitive per batch"), PackedMesh->Batches.Num(), CountPrimitives(*MeshComponent));
			});
		});

		Describe("Primitives", [this]()
		{
			It("RegistersOnePrimitivePerBatch", [this]()
			{
				UPackedMesh* PackedMesh = nullptr;
				verse::mesh_component* MeshComponent = MakePackedMeshEntity(3, 2, PackedMesh);
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), MeshComponent);
				ENTITY_TEST_EQUAL(TEXT("Two batches built"), 2, PackedMesh->Batches.Num());
				AddToScene();

				ENTITY_TEST_EQUAL(TEXT("One primitive per batch"), PackedMesh->Batches.Num(), CountPrimitives(*MeshComponent));
				ENTITY_TEST_NULL(TEXT("A packed mesh is not a single render primitive"), MeshComponent->GetImplementationAs<FMeshEntityComponentImpl>());
				UE::PackedMeshTests::ForEachPrimitive(*MeshComponent, [this](IPrimitiveComponent& Primitive)
				{
					ENTITY_TEST_TRUE(TEXT("Render state created"), Primitive.IsRenderStateCreated());
					if (UE::PackedMeshTests::HasSceneProxies())
					{
						ENTITY_TEST_NOT_NULL(TEXT("Scene proxy created"), Primitive.GetSceneProxy());
					}
				});
			});

			It("ExposesOneStaticMeshInterfacePerBatch", [this]()
			{
				UPackedMesh* PackedMesh = nullptr;
				verse::mesh_component* MeshComponent = MakePackedMeshEntity(1, 1, PackedMesh);
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), MeshComponent);
				AddToScene();

				TArray<UStaticMesh*> Meshes;
				UE::PackedMeshTests::ForEachStaticMeshInterface(*MeshComponent, [&Meshes](IStaticMeshComponent& Interface)
				{
					Meshes.Add(Interface.GetStaticMesh());
				});
				ENTITY_TEST_EQUAL(TEXT("Two static mesh interfaces"), 2, Meshes.Num());
				ENTITY_TEST_TRUE(TEXT("Cube batch exposed"), Meshes.Contains(CubeMesh));
				ENTITY_TEST_TRUE(TEXT("Sphere batch exposed"), Meshes.Contains(SphereMesh));
			});

			It("ResolvesTheBatchesInBatchOrder", [this]()
			{
				UPackedMesh* PackedMesh = nullptr;
				verse::mesh_component* MeshComponent = MakePackedMeshEntity(1, 1, PackedMesh);
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), MeshComponent);
				AddToScene();

				TArray<UStaticMesh*> Meshes;
				UE::PackedMeshTests::ForEachStaticMeshInterface(*MeshComponent, [&Meshes](IStaticMeshComponent& Interface)
				{
					Meshes.Add(Interface.GetStaticMesh());
				});
				ENTITY_TEST_EQUAL(TEXT("One interface per batch"), PackedMesh->Batches.Num(), Meshes.Num());
				for (int32 BatchIndex = 0; BatchIndex < Meshes.Num(); ++BatchIndex)
				{
					ENTITY_TEST_TRUE(TEXT("Interfaces follow the batch order"), Meshes[BatchIndex] == PackedMesh->Batches[BatchIndex].Mesh);
				}
			});

			It("IsVisitedOncePerBatchByTheObjectCacheIterator", [this]()
			{
				UPackedMesh* PackedMesh = nullptr;
				verse::mesh_component* MeshComponent = MakePackedMeshEntity(1, 1, PackedMesh);
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), MeshComponent);
				AddToScene();

				TSet<IPrimitiveComponent*> BatchPrimitives;
				UE::PackedMeshTests::ForEachPrimitive(*MeshComponent, [&BatchPrimitives](IPrimitiveComponent& Primitive)
				{
					BatchPrimitives.Add(&Primitive);
				});

				int32 NumVisits = 0;
				for (TComponentInterfaceIterator<IPrimitiveComponent> InterfaceIt; InterfaceIt; ++InterfaceIt)
				{
					NumVisits += BatchPrimitives.Contains(*InterfaceIt) ? 1 : 0;
				}
				ENTITY_TEST_EQUAL(TEXT("The object cache iterator visits each batch once"), BatchPrimitives.Num(), NumVisits);
			});
		});

		Describe("Bounds", [this]()
		{
			It("EqualTheTransformedPackedMeshBounds", [this]()
			{
				UPackedMesh* PackedMesh = nullptr;
				verse::mesh_component* MeshComponent = MakePackedMeshEntity(4, 0, PackedMesh);
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), MeshComponent);
				verse::transform_component* TransformComponent = Entity->GetComponentByType<verse::transform_component>();
				TransformComponent->SetLocalFTransform(FTransform(FQuat::Identity, FVector(0.0, 0.0, 500.0)));
				AddToScene();

				// Four cubes bucket into a single batch, so the batch bounds and the packed mesh bounds coincide here.
				const FBox Expected = PackedMesh->LocalBounds.ShiftBy(FVector(0.0, 0.0, 500.0));
				const FBox SelfBounds = UE::SceneGraphAPI::GetSelfLocalBounds(Entity);
				ENTITY_TEST_TRUE(TEXT("Component local bounds match the packed mesh"), SelfBounds.Equals(PackedMesh->LocalBounds, 1.0));
				ENTITY_TEST_EQUAL(TEXT("One primitive"), 1, CountPrimitives(*MeshComponent));

				UE::PackedMeshTests::ForEachPrimitive(*MeshComponent, [this, &Expected](IPrimitiveComponent& Primitive)
				{
					ENTITY_TEST_TRUE(TEXT("Primitive bounds are the shifted packed mesh bounds"), Primitive.GetBounds().GetBox().Equals(Expected, 1.0));
				});
			});

			It("RefreshesTheCachedFallbackAfterARebuildInPlaceMadeWhileInTheWorld", [this]()
			{
				UPackedMesh* PackedMesh = nullptr;
				verse::mesh_component* MeshComponent = MakePackedMeshEntity(1, 0, PackedMesh);
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), MeshComponent);
				AddToScene();
				UE::PackedMeshTests::TickWorld(*World, 2);

				FBoundedBox PreRebuildBox;
				MeshComponent->GetBoundedLocalBox(PreRebuildBox);

				// Rebuilding while the component stays in the world exercises RecreateStatesForRebuiltPackedMesh's
				// AddToWorld path, which the component never sees; the cached fallback below is refreshed when the
				// component takes the implementation out of the world.
				FPackedMeshBuildInput NewInput;
				FPackedMeshBuildInput::FInstance& Instance = NewInput.Instances.AddDefaulted_GetRef();
				Instance.Mesh = CubeMesh;
				Instance.Transform = FTransform(FQuat::Identity, FVector::ZeroVector, FVector(4.0, 4.0, 4.0));
				ENTITY_TEST_TRUE(TEXT("The rebuild succeeds"), FPackedMeshBuilder::RebuildInPlace(NewInput, *PackedMesh));
				UE::PackedMeshTests::TickWorld(*World, 2);

				FBoundedBox InWorldBox;
				MeshComponent->GetBoundedLocalBox(InWorldBox);
				ENTITY_TEST_FALSE(TEXT("The rebuild actually changed the local bounds"), FBoundedBox::ToFBox(InWorldBox).Equals(FBoundedBox::ToFBox(PreRebuildBox), 1.0));

				// Leaving the world switches GetBoundedLocalBox to the cached fallback: it should reflect the
				// rebuilt batch, not the bounds the component had before the rebuild.
				FEntityAutomationAccess::NotifyRemovingFromScene(Entity, World);
				FBoundedBox FallbackBox;
				MeshComponent->GetBoundedLocalBox(FallbackBox);
				ENTITY_TEST_TRUE(TEXT("The out-of-world fallback matches the rebuilt bounds"), FBoundedBox::ToFBox(FallbackBox).Equals(FBoundedBox::ToFBox(InWorldBox), 1.0));
			});
		});

		Describe("Transform", [this]()
		{
			It("MovingTheEntityMovesEveryPrimitiveAndKeepsAProxy", [this]()
			{
				UPackedMesh* PackedMesh = nullptr;
				verse::mesh_component* MeshComponent = MakePackedMeshEntity(2, 1, PackedMesh);
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), MeshComponent);
				AddToScene();
				UE::PackedMeshTests::TickWorld(*World, 1);

				// Every batch keeps its own bounds, so each primitive is compared against its own pre-move box.
				TArray<FBox> ExpectedBoxes;
				UE::PackedMeshTests::ForEachPrimitive(*MeshComponent, [&ExpectedBoxes](IPrimitiveComponent& Primitive)
				{
					ExpectedBoxes.Add(Primitive.GetBounds().GetBox().ShiftBy(FVector(1000.0, 0.0, 0.0)));
				});
				ENTITY_TEST_EQUAL(TEXT("Two batches to follow"), 2, ExpectedBoxes.Num());

				verse::transform_component* TransformComponent = Entity->GetComponentByType<verse::transform_component>();
				TransformComponent->SetGlobalFTransform(FTransform(FQuat::Identity, FVector(1000.0, 0.0, 0.0)));
				UE::PackedMeshTests::TickWorld(*World, 2);

				int32 PrimitiveIndex = 0;
				UE::PackedMeshTests::ForEachPrimitive(*MeshComponent, [this, &ExpectedBoxes, &PrimitiveIndex](IPrimitiveComponent& Primitive)
				{
					ENTITY_TEST_TRUE(TEXT("Primitive transform follows the entity"), Primitive.GetTransform().GetLocation().Equals(FVector(1000.0, 0.0, 0.0), 0.1));
					ENTITY_TEST_TRUE(TEXT("Primitive bounds follow the entity"), Primitive.GetBounds().GetBox().Equals(ExpectedBoxes[PrimitiveIndex], 1.0));
					if (UE::PackedMeshTests::HasSceneProxies())
					{
						ENTITY_TEST_NOT_NULL(TEXT("Proxy still present after the recreate"), Primitive.GetSceneProxy());
					}
					++PrimitiveIndex;
				});
			});

			It("DrawsEveryPrimitiveWithTheEntitysRenderOffset", [this]()
			{
				UPackedMesh* PackedMesh = nullptr;
				verse::mesh_component* MeshComponent = MakePackedMeshEntity(2, 1, PackedMesh);
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), MeshComponent);
				AddToScene();
				UE::PackedMeshTests::TickWorld(*World, 1);

				// Every batch keeps its own bounds, so each primitive is compared against its own box where the entity is simulated.
				const FVector Offset(300.0, 0.0, 0.0);
				TArray<FBox> ExpectedBoxes;
				UE::PackedMeshTests::ForEachPrimitive(*MeshComponent, [&ExpectedBoxes, &Offset](IPrimitiveComponent& Primitive)
				{
					ExpectedBoxes.Add(Primitive.GetBounds().GetBox().ShiftBy(Offset));
				});
				ENTITY_TEST_EQUAL(TEXT("Two batches to follow"), 2, ExpectedBoxes.Num());

				verse::transform_component* TransformComponent = Entity->GetComponentByType<verse::transform_component>();
				ENTITY_TEST_NOT_NULL(TEXT("The entity has a transform"), TransformComponent);
				FEntityTestHelpers::FScopedRenderOffsetHandler Handler(*World);
				Handler.Drawn = TransformComponent;
				Handler.Simulated = TransformComponent->GetGlobalFTransform();
				Handler.Offset = Offset;
				TransformComponent->SignalRenderTransformChanged();
				UE::PackedMeshTests::TickWorld(*World, 2);

				int32 PrimitiveIndex = 0;
				UE::PackedMeshTests::ForEachPrimitive(*MeshComponent, [this, &ExpectedBoxes, &PrimitiveIndex](IPrimitiveComponent& Primitive)
				{
					ENTITY_TEST_TRUE(TEXT("Primitive bounds follow where the entity is drawn, on the transform's signal alone"), Primitive.GetBounds().GetBox().Equals(ExpectedBoxes[PrimitiveIndex], 1.0));
					++PrimitiveIndex;
				});
			});
		});

		Describe("TextureStreaming", [this]()
		{
			It("ScalesByBothInstanceAndComponentScaleLikeAnEquivalentISM", [this]()
			{
				Entity = NewObject<verse::entity>(World, NAME_None, RF_Transient);
				FPackedMeshBuildInput Input;
				FPackedMeshBuildInput::FInstance& InstanceA = Input.Instances.AddDefaulted_GetRef();
				InstanceA.Mesh = CubeMesh;
				InstanceA.Transform = FTransform(FQuat::Identity, FVector(0.0, 0.0, 0.0), FVector(1.0, 1.0, 1.0));
				FPackedMeshBuildInput::FInstance& InstanceB = Input.Instances.AddDefaulted_GetRef();
				InstanceB.Mesh = CubeMesh;
				InstanceB.Transform = FTransform(FQuat::Identity, FVector(200.0, 0.0, 0.0), FVector(2.0, 1.0, 1.0));
				UPackedMesh* PackedMesh = FPackedMeshBuilder::Build(Input, GetTransientPackage());
				verse::mesh_component* MeshComponent = AttachMeshComponent(PackedMesh);
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), MeshComponent);

				// A component-level scale on top of the per-instance ones above, so both scales have to combine the way a real ISM does.
				verse::transform_component* TransformComponent = Entity->GetComponentByType<verse::transform_component>();
				const FTransform ComponentTransform(FQuat::Identity, FVector(1000.0, 0.0, 0.0), FVector(3.0, 1.0, 1.0));
				TransformComponent->SetLocalFTransform(ComponentTransform);
				AddToScene();
				UE::PackedMeshTests::TickWorld(*World, 1);

				ENTITY_TEST_EQUAL(TEXT("Both instances bucket into one batch"), 1, PackedMesh->Batches.Num());
				const float ActualScale = UE::SceneGraph::PackedMesh::GetBatchTextureStreamingTransformScale(*MeshComponent, 0);

				// The comparable real component: same mesh, same per-instance transforms relative to the component, same world transform.
				UInstancedStaticMeshComponent* ReferenceComponent = NewObject<UInstancedStaticMeshComponent>(GetTransientPackage(), NAME_None, RF_Transient);
				ReferenceComponent->SetStaticMesh(CubeMesh);
				ReferenceComponent->AddInstance(InstanceA.Transform);
				ReferenceComponent->AddInstance(InstanceB.Transform);
				ReferenceComponent->SetWorldTransform(ComponentTransform);
				const float ExpectedScale = ReferenceComponent->GetTextureStreamingTransformScale();

				ENTITY_TEST_TRUE(TEXT("Streaming scale matches the weighted ISM formula"), FMath::IsNearlyEqual(ActualScale, ExpectedScale, 0.01f));
			});

			It("FollowsARebuildThatChangesTheBakedInstanceScales", [this]()
			{
				// The instance factor is computed once per batch render state, which only a rebuild replaces.
				Entity = NewObject<verse::entity>(World, NAME_None, RF_Transient);
				FPackedMeshBuildInput Input;
				FPackedMeshBuildInput::FInstance& Instance = Input.Instances.AddDefaulted_GetRef();
				Instance.Mesh = CubeMesh;
				Instance.Transform = FTransform(FQuat::Identity, FVector::ZeroVector, FVector(2.0, 1.0, 1.0));
				UPackedMesh* PackedMesh = FPackedMeshBuilder::Build(Input, GetTransientPackage());
				verse::mesh_component* MeshComponent = AttachMeshComponent(PackedMesh);
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), MeshComponent);
				AddToScene();
				UE::PackedMeshTests::TickWorld(*World, 1);
				ENTITY_TEST_TRUE(TEXT("The instance scale sets the streaming scale"), FMath::IsNearlyEqual(UE::SceneGraph::PackedMesh::GetBatchTextureStreamingTransformScale(*MeshComponent, 0), 2.0f, 0.01f));

				MeshComponent->SetCastShadow(false);
				UE::PackedMeshTests::TickWorld(*World, 1);
				ENTITY_TEST_TRUE(TEXT("A visual refresh keeps the streaming scale"), FMath::IsNearlyEqual(UE::SceneGraph::PackedMesh::GetBatchTextureStreamingTransformScale(*MeshComponent, 0), 2.0f, 0.01f));

				Input.Instances[0].Transform.SetScale3D(FVector(4.0, 1.0, 1.0));
				ENTITY_TEST_TRUE(TEXT("Rebuild reports success"), FPackedMeshBuilder::RebuildInPlace(Input, *PackedMesh));
				UE::PackedMeshTests::TickWorld(*World, 1);
				ENTITY_TEST_TRUE(TEXT("The rebuilt instance scale sets the streaming scale"), FMath::IsNearlyEqual(UE::SceneGraph::PackedMesh::GetBatchTextureStreamingTransformScale(*MeshComponent, 0), 4.0f, 0.01f));
			});
		});

		Describe("NetMode", [this]()
		{
			It("CreatesRenderStatesEverywhereExceptDedicatedServers", [this]()
			{
				ENTITY_TEST_TRUE(TEXT("Standalone renders"), UE::SceneGraph::PackedMesh::ShouldCreateRenderStates(NM_Standalone));
				ENTITY_TEST_TRUE(TEXT("Client renders"), UE::SceneGraph::PackedMesh::ShouldCreateRenderStates(NM_Client));
				ENTITY_TEST_TRUE(TEXT("Listen server renders"), UE::SceneGraph::PackedMesh::ShouldCreateRenderStates(NM_ListenServer));
				ENTITY_TEST_FALSE(TEXT("Dedicated server does not render"), UE::SceneGraph::PackedMesh::ShouldCreateRenderStates(NM_DedicatedServer));
			});
		});

		Describe("EffectiveDescriptor", [this]()
		{
			It("KeepsTheBatchValueWhileTheComponentPropertyIsAtItsClassDefault", [this]()
			{
				UPackedMesh* PackedMesh = nullptr;
				verse::mesh_component* MeshComponent = MakePackedMeshEntity(1, 0, PackedMesh);
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), MeshComponent);
				FSoftISMComponentDescriptor BatchDescriptor;
				BatchDescriptor.bCastShadow = false;
				BatchDescriptor.TranslucencySortPriority = 5;

				ENTITY_TEST_TRUE(TEXT("CastShadow starts at its class default"), UE::SceneGraph::PackedMesh::IsComponentPropertyAtClassDefault(*MeshComponent, FName("CastShadow")));
				FSoftISMComponentDescriptor Effective;
				UE::SceneGraph::PackedMesh::ComputeEffectiveDescriptor(*MeshComponent, BatchDescriptor, Effective);
				ENTITY_TEST_FALSE(TEXT("Batch shadow flag wins"), Effective.bCastShadow);
				ENTITY_TEST_EQUAL(TEXT("Batch sort priority wins"), 5, Effective.TranslucencySortPriority);
				ENTITY_TEST_TRUE(TEXT("Mobility forced to static"), Effective.Mobility == EComponentMobility::Static);
			});

			It("KeepsTheInstanceCullDistancesOffTheBatchPrimitive", [this]()
			{
				// A batch's bounds can span a whole level and shadow views cull a primitive by the distance to its bounds origin, so
				// a primitive-wide limit would cull nearby instances along with the batch. Per-instance culling applies them alone.
				UPackedMesh* PackedMesh = nullptr;
				verse::mesh_component* MeshComponent = MakePackedMeshEntity(1, 0, PackedMesh);
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), MeshComponent);
				ENTITY_TEST_EQUAL(TEXT("One batch"), 1, PackedMesh->Batches.Num());
				FSoftISMComponentDescriptor Effective;
				Effective.InstanceMinDrawDistance = 100;
				Effective.InstanceStartCullDistance = 4000;
				Effective.InstanceEndCullDistance = 5000;
				TArray<URuntimeVirtualTexture*> ScratchRuntimeVirtualTextures;
				FInstancedStaticMeshSceneProxyDesc ProxyDesc;
				UE::SceneGraph::PackedMesh::ApplyEffectiveDescriptor(Effective, PackedMesh->Batches[0], ScratchRuntimeVirtualTextures, ProxyDesc);

				ENTITY_TEST_EQUAL(TEXT("Instances keep their min draw distance"), 100, ProxyDesc.InstanceMinDrawDistance);
				ENTITY_TEST_EQUAL(TEXT("Instances keep their start cull distance"), 4000, ProxyDesc.InstanceStartCullDistance);
				ENTITY_TEST_EQUAL(TEXT("Instances keep their end cull distance"), 5000, ProxyDesc.InstanceEndCullDistance);
				ENTITY_TEST_EQUAL(TEXT("The batch primitive has no min draw distance"), 0.0f, ProxyDesc.MinDrawDistance);
				ENTITY_TEST_EQUAL(TEXT("The batch primitive has no max draw distance"), 0.0f, ProxyDesc.CachedMaxDrawDistance);
			});

			It("LetsAChangedComponentPropertyOverrideEveryBatch", [this]()
			{
				UPackedMesh* PackedMesh = nullptr;
				verse::mesh_component* MeshComponent = MakePackedMeshEntity(1, 0, PackedMesh);
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), MeshComponent);
				FSoftISMComponentDescriptor CastingBatch;
				CastingBatch.bCastShadow = true;
				FSoftISMComponentDescriptor NonCastingBatch;
				NonCastingBatch.bCastShadow = false;
				FSoftISMComponentDescriptor Effective;

				MeshComponent->SetCastShadow(false);
				ENTITY_TEST_FALSE(TEXT("CastShadow left its class default"), UE::SceneGraph::PackedMesh::IsComponentPropertyAtClassDefault(*MeshComponent, FName("CastShadow")));
				UE::SceneGraph::PackedMesh::ComputeEffectiveDescriptor(*MeshComponent, CastingBatch, Effective);
				ENTITY_TEST_FALSE(TEXT("Component override beats a casting batch"), Effective.bCastShadow);
				UE::SceneGraph::PackedMesh::ComputeEffectiveDescriptor(*MeshComponent, NonCastingBatch, Effective);
				ENTITY_TEST_FALSE(TEXT("Component override agrees with a non-casting batch"), Effective.bCastShadow);

				MeshComponent->SetCastShadow(true);
				ENTITY_TEST_TRUE(TEXT("Back at the class default"), UE::SceneGraph::PackedMesh::IsComponentPropertyAtClassDefault(*MeshComponent, FName("CastShadow")));
				UE::SceneGraph::PackedMesh::ComputeEffectiveDescriptor(*MeshComponent, NonCastingBatch, Effective);
				ENTITY_TEST_FALSE(TEXT("Batch value wins again once the component is back at its default"), Effective.bCastShadow);
			});

			It("AndsTheRuntimeGates", [this]()
			{
				UPackedMesh* PackedMesh = nullptr;
				verse::mesh_component* MeshComponent = MakePackedMeshEntity(1, 0, PackedMesh);
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), MeshComponent);
				FSoftISMComponentDescriptor BatchDescriptor;
				FSoftISMComponentDescriptor Effective;

				BatchDescriptor.bVisible = true;
				MeshComponent->SetIsVisible(Eaccessor{}, false);
				UE::SceneGraph::PackedMesh::ComputeEffectiveDescriptor(*MeshComponent, BatchDescriptor, Effective);
				ENTITY_TEST_FALSE(TEXT("Component off turns the batch off"), Effective.bVisible);

				MeshComponent->SetIsVisible(Eaccessor{}, true);
				BatchDescriptor.bVisible = false;
				UE::SceneGraph::PackedMesh::ComputeEffectiveDescriptor(*MeshComponent, BatchDescriptor, Effective);
				ENTITY_TEST_FALSE(TEXT("Batch off stays off"), Effective.bVisible);

				BatchDescriptor.bVisible = true;
				UE::SceneGraph::PackedMesh::ComputeEffectiveDescriptor(*MeshComponent, BatchDescriptor, Effective);
				ENTITY_TEST_TRUE(TEXT("Both on is on"), Effective.bVisible);

				MeshComponent->SetHiddenInGame(true);
				UE::SceneGraph::PackedMesh::ComputeEffectiveDescriptor(*MeshComponent, BatchDescriptor, Effective);
				ENTITY_TEST_TRUE(TEXT("Component hidden hides the batch"), Effective.bHiddenInGame);
			});

			It("MarksOnlyBatchesWhoseEffectiveValuesChanged", [this]()
			{
				UPackedMesh* PackedMesh = nullptr;
				verse::mesh_component* MeshComponent = MakeShadowBatchesEntity(PackedMesh);
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), MeshComponent);
				ENTITY_TEST_EQUAL(TEXT("Two batches from the two descriptors"), 2, PackedMesh->Batches.Num());
				AddToScene();
				UE::PackedMeshTests::TickWorld(*World, 1);

				IPrimitiveComponent* CastingBatch = nullptr;
				IPrimitiveComponent* NonCastingBatch = nullptr;
				UE::PackedMeshTests::ForEachPrimitive(*MeshComponent, [&CastingBatch, &NonCastingBatch](IPrimitiveComponent& Primitive)
				{
					if (Primitive.GetBounds().Origin.X < 250.0)
					{
						CastingBatch = &Primitive;
					}
					else
					{
						NonCastingBatch = &Primitive;
					}
				});
				ENTITY_TEST_NOT_NULL(TEXT("Casting batch found"), CastingBatch);
				ENTITY_TEST_NOT_NULL(TEXT("Non-casting batch found"), NonCastingBatch);
				ENTITY_TEST_FALSE(TEXT("Casting batch clean before"), CastingBatch->IsRenderStateDirty());
				ENTITY_TEST_FALSE(TEXT("Non-casting batch clean before"), NonCastingBatch->IsRenderStateDirty());

				MeshComponent->SetCastShadow(false);
				ENTITY_TEST_TRUE(TEXT("Casting batch changes and is marked dirty"), CastingBatch->IsRenderStateDirty());
				ENTITY_TEST_FALSE(TEXT("Non-casting batch keeps its value and stays clean"), NonCastingBatch->IsRenderStateDirty());
			});

			It("LetsAChangedVisibleInRayTracingOverrideEveryBatch", [this]()
			{
				UPackedMesh* PackedMesh = nullptr;
				verse::mesh_component* MeshComponent = MakePackedMeshEntity(1, 0, PackedMesh);
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), MeshComponent);
				FSoftISMComponentDescriptor TracedBatch;
				TracedBatch.bVisibleInRayTracing = true;
				FSoftISMComponentDescriptor Effective;

				UE::SceneGraph::PackedMesh::ComputeEffectiveDescriptor(*MeshComponent, TracedBatch, Effective);
				ENTITY_TEST_TRUE(TEXT("Batch value wins while the component is at its class default"), Effective.bVisibleInRayTracing);

				MeshComponent->SetVisibleInRayTracing(false);
				ENTITY_TEST_FALSE(TEXT("VisibleInRayTracing left its class default"), UE::SceneGraph::PackedMesh::IsComponentPropertyAtClassDefault(*MeshComponent, FName("VisibleInRayTracing")));
				UE::SceneGraph::PackedMesh::ComputeEffectiveDescriptor(*MeshComponent, TracedBatch, Effective);
				ENTITY_TEST_FALSE(TEXT("Component override takes a traced batch out of ray tracing"), Effective.bVisibleInRayTracing);
			});

			It("LetsAChangedEvaluateWorldPositionOffsetOverrideEveryBatch", [this]()
			{
				UPackedMesh* PackedMesh = nullptr;
				verse::mesh_component* MeshComponent = MakePackedMeshEntity(1, 0, PackedMesh);
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), MeshComponent);
				FSoftISMComponentDescriptor FalseWPOBatch;
				FalseWPOBatch.bEvaluateWorldPositionOffset = false;
				FSoftISMComponentDescriptor WPOBatch;
				WPOBatch.bEvaluateWorldPositionOffset = true;
				FSoftISMComponentDescriptor Effective;

				UE::SceneGraph::PackedMesh::ComputeEffectiveDescriptor(*MeshComponent, FalseWPOBatch, Effective);
				ENTITY_TEST_FALSE(TEXT("False batch value wins over true component class default"), Effective.bEvaluateWorldPositionOffset);

				UE::SceneGraph::PackedMesh::ComputeEffectiveDescriptor(*MeshComponent, WPOBatch, Effective);
				ENTITY_TEST_TRUE(TEXT("True batch value stays true while the component is at its class default"), Effective.bEvaluateWorldPositionOffset);

				MeshComponent->SetEvaluateWorldPositionOffset(false);
				ENTITY_TEST_FALSE(TEXT("EvaluateWorldPositionOffset left its class default"), UE::SceneGraph::PackedMesh::IsComponentPropertyAtClassDefault(*MeshComponent, FName("EvaluateWorldPositionOffset")));
				UE::SceneGraph::PackedMesh::ComputeEffectiveDescriptor(*MeshComponent, WPOBatch, Effective);
				ENTITY_TEST_FALSE(TEXT("Component override disables WPO evaluation on a batch"), Effective.bEvaluateWorldPositionOffset);
			});

			It("TakesEveryBatchOutOfRayTracingWhenTheComponentLeavesIt", [this]()
			{
				UPackedMesh* PackedMesh = nullptr;
				verse::mesh_component* MeshComponent = MakePackedMeshEntity(1, 1, PackedMesh);
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), MeshComponent);
				AddToScene();
				UE::PackedMeshTests::TickWorld(*World, 1);
				ENTITY_TEST_EQUAL(TEXT("Two batches"), 2, CountPrimitives(*MeshComponent));

				MeshComponent->SetVisibleInRayTracing(false);
				int32 NumDirtyBatches = 0;
				UE::PackedMeshTests::ForEachPrimitive(*MeshComponent, [&NumDirtyBatches](IPrimitiveComponent& Primitive)
				{
					NumDirtyBatches += Primitive.IsRenderStateDirty() ? 1 : 0;
				});
				ENTITY_TEST_EQUAL(TEXT("Every batch is marked dirty"), 2, NumDirtyBatches);

				// The scene fills in the proxy description as it creates the proxy, which the null scene never does.
				if (!UE::PackedMeshTests::CanInspectSceneProxies(*this))
				{
					return;
				}
				TickWorldAndFlushRenderingCommands(1);
				const int32 NumProxies = CountPrimitivesWhere(*MeshComponent, [](const FPrimitiveSceneProxy&)
				{
					return true;
				});
				const int32 NumTracedProxies = CountPrimitivesWhere(*MeshComponent, [](const FPrimitiveSceneProxy& Proxy)
				{
					return Proxy.IsVisibleInRayTracing();
				});
				ENTITY_TEST_EQUAL(TEXT("Both batches are rebuilt with a proxy"), 2, NumProxies);
				ENTITY_TEST_EQUAL(TEXT("No rebuilt batch proxy is ray traced"), 0, NumTracedProxies);
			});

			It("TightensTheBatchInstanceCullDistancesToTheComponentMaxDrawDistance", [this]()
			{
				UPackedMesh* PackedMesh = nullptr;
				verse::mesh_component* MeshComponent = MakePackedMeshEntity(1, 0, PackedMesh);
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), MeshComponent);
				FSoftISMComponentDescriptor FadingBatch;
				FadingBatch.InstanceStartCullDistance = 4000;
				FadingBatch.InstanceEndCullDistance = 5000;
				const FSoftISMComponentDescriptor UnculledBatch;
				FSoftISMComponentDescriptor Effective;

				UE::SceneGraph::PackedMesh::ComputeEffectiveDescriptor(*MeshComponent, FadingBatch, Effective);
				ENTITY_TEST_EQUAL(TEXT("No component limit keeps the batch start"), 4000, Effective.InstanceStartCullDistance);
				ENTITY_TEST_EQUAL(TEXT("No component limit keeps the batch end"), 5000, Effective.InstanceEndCullDistance);

				MeshComponent->SetMaxDrawDistance(3000.0);
				UE::SceneGraph::PackedMesh::ComputeEffectiveDescriptor(*MeshComponent, FadingBatch, Effective);
				ENTITY_TEST_EQUAL(TEXT("A nearer component limit replaces the batch end"), 3000, Effective.InstanceEndCullDistance);
				ENTITY_TEST_EQUAL(TEXT("A nearer component limit hard-culls"), 0, Effective.InstanceStartCullDistance);
				UE::SceneGraph::PackedMesh::ComputeEffectiveDescriptor(*MeshComponent, UnculledBatch, Effective);
				ENTITY_TEST_EQUAL(TEXT("A batch with no end takes the component limit"), 3000, Effective.InstanceEndCullDistance);

				MeshComponent->SetMaxDrawDistance(20000.0);
				UE::SceneGraph::PackedMesh::ComputeEffectiveDescriptor(*MeshComponent, FadingBatch, Effective);
				ENTITY_TEST_EQUAL(TEXT("A farther component limit keeps the batch start"), 4000, Effective.InstanceStartCullDistance);
				ENTITY_TEST_EQUAL(TEXT("A farther component limit keeps the batch end"), 5000, Effective.InstanceEndCullDistance);

				MeshComponent->SetMaxDrawDistance(0.25);
				UE::SceneGraph::PackedMesh::ComputeEffectiveDescriptor(*MeshComponent, UnculledBatch, Effective);
				ENTITY_TEST_EQUAL(TEXT("A limit below 1 cm still culls"), 1, Effective.InstanceEndCullDistance);

				MeshComponent->SetNeverDistanceCull(true);
				UE::SceneGraph::PackedMesh::ComputeEffectiveDescriptor(*MeshComponent, FadingBatch, Effective);
				ENTITY_TEST_EQUAL(TEXT("NeverDistanceCull clears the start"), 0, Effective.InstanceStartCullDistance);
				ENTITY_TEST_EQUAL(TEXT("NeverDistanceCull clears the end"), 0, Effective.InstanceEndCullDistance);
			});

			// A Verse write skips the setter clamp, so the test writes the backing property as a Verse write does
			It("SaturatesAnOutOfRangeComponentMaxDrawDistance", [this]()
			{
				UPackedMesh* PackedMesh = nullptr;
				verse::mesh_component* MeshComponent = MakePackedMeshEntity(1, 0, PackedMesh);
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), MeshComponent);
				const FName MaxDrawDistanceName = ::Verse::Names::VersePropToUEFName(TEXT("MaxDrawDistance"));
				FDoubleProperty* MaxDrawDistanceProperty = CastField<FDoubleProperty>(MeshComponent->GetClass()->FindPropertyByName(MaxDrawDistanceName));
				ENTITY_TEST_NOT_NULL(TEXT("mesh_component has a MaxDrawDistance float field"), MaxDrawDistanceProperty);
				FSoftISMComponentDescriptor CulledBatch;
				CulledBatch.InstanceEndCullDistance = 5000;
				const FSoftISMComponentDescriptor UnculledBatch;
				FSoftISMComponentDescriptor Effective;

				MeshComponent->SetMaxDrawDistance(TNumericLimits<double>::Max());
				UE::SceneGraph::PackedMesh::ComputeEffectiveDescriptor(*MeshComponent, UnculledBatch, Effective);
				ENTITY_TEST_EQUAL(TEXT("A huge limit saturates the batch end"), MAX_int32, Effective.InstanceEndCullDistance);

				MaxDrawDistanceProperty->SetPropertyValue_InContainer(MeshComponent, -100.0);
				UE::SceneGraph::PackedMesh::ComputeEffectiveDescriptor(*MeshComponent, CulledBatch, Effective);
				ENTITY_TEST_EQUAL(TEXT("A negative limit keeps the batch end"), 5000, Effective.InstanceEndCullDistance);
				UE::SceneGraph::PackedMesh::ComputeEffectiveDescriptor(*MeshComponent, UnculledBatch, Effective);
				ENTITY_TEST_EQUAL(TEXT("A negative limit leaves an unculled batch unculled"), 0, Effective.InstanceEndCullDistance);

				MaxDrawDistanceProperty->SetPropertyValue_InContainer(MeshComponent, std::numeric_limits<double>::quiet_NaN());
				UE::SceneGraph::PackedMesh::ComputeEffectiveDescriptor(*MeshComponent, CulledBatch, Effective);
				ENTITY_TEST_EQUAL(TEXT("A NaN limit keeps the batch end"), 5000, Effective.InstanceEndCullDistance);
				UE::SceneGraph::PackedMesh::ComputeEffectiveDescriptor(*MeshComponent, UnculledBatch, Effective);
				ENTITY_TEST_EQUAL(TEXT("A NaN limit leaves an unculled batch unculled"), 0, Effective.InstanceEndCullDistance);
			});

			// A part left untouched bakes into the default descriptor entry. With the packed component untouched as well,
			// every value the effective descriptor can take from the component falls back on the batch's own, so the batch
			// has to hold what an untouched mesh_component draws a plain mesh with: otherwise the packed mesh renders unlike
			// its parts, and its component, already at its default, has no value left to set that would correct it.
			It("RendersABatchBakedFromUntouchedPartsAsAnUntouchedMeshComponentRendersItsMesh", [this]()
			{
				UE::PackedMeshTests::FPackedMeshEntity Packed = UE::PackedMeshTests::MakePackedMeshEntity(*World, BuildPackedMesh(World, 1, 0));
				ON_SCOPE_EXIT
				{
					UE::PackedMeshTests::Shutdown(Packed, *World);
				};
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), Packed.MeshComponent);
				ENTITY_TEST_EQUAL(TEXT("One batch"), 1, Packed.PackedMesh->Batches.Num());
				verse::mesh_component* PlainComponent = MakeStaticMeshEntity(CubeMesh);

				FSoftISMComponentDescriptor Effective;
				UE::SceneGraph::PackedMesh::ComputeEffectiveDescriptor(*Packed.MeshComponent, Packed.PackedMesh->Batches[0].Descriptor, Effective);

				// Reports without returning, so one run names every property that renders differently.
				const auto ExpectSameAsPlain = [this](const TCHAR* Property, int64 BatchValue, int64 PlainValue)
				{
					if (BatchValue != PlainValue)
					{
						AddError(FString::Printf(TEXT("%s: the packed batch renders %lld where a plain mesh_component renders %lld"), Property, BatchValue, PlainValue));
					}
				};

				// A mesh_component drawing a static mesh copies these getters onto its proxy description as they are, and
				// gates its whole primitive on the detail mode.
				ExpectSameAsPlain(TEXT("CastShadow"), Effective.bCastShadow, PlainComponent->GetCastShadow());
				ExpectSameAsPlain(TEXT("CastShadowAsTwoSided"), Effective.bCastShadowAsTwoSided, PlainComponent->GetCastShadowAsTwoSided());
				ExpectSameAsPlain(TEXT("CastHiddenShadow"), Effective.bCastHiddenShadow, PlainComponent->GetCastHiddenShadow());
				ExpectSameAsPlain(TEXT("CastFarShadow"), Effective.bCastFarShadow, PlainComponent->GetCastFarShadow());
				ExpectSameAsPlain(TEXT("CastInsetShadow"), Effective.bCastInsetShadow, PlainComponent->GetCastInsetShadow());
				ExpectSameAsPlain(TEXT("CastContactShadow"), Effective.bCastContactShadow, PlainComponent->GetCastContactShadow());
				ExpectSameAsPlain(TEXT("AffectDynamicIndirectLighting"), Effective.bAffectDynamicIndirectLighting, PlainComponent->GetAffectDynamicIndirectLighting());
				ExpectSameAsPlain(TEXT("AffectIndirectLightingWhileHidden"), Effective.bAffectDynamicIndirectLightingWhileHidden, PlainComponent->GetAffectIndirectLightingWhileHidden());
				ExpectSameAsPlain(TEXT("ReceivesDecals"), Effective.bReceivesDecals, PlainComponent->GetReceivesDecals());
				ExpectSameAsPlain(TEXT("RenderCustomDepth"), Effective.bRenderCustomDepth, PlainComponent->GetRenderCustomDepth());
				ExpectSameAsPlain(TEXT("CustomDepthStencilValue"), Effective.CustomDepthStencilValue, PlainComponent->GetCustomDepthStencilValue());
				ExpectSameAsPlain(TEXT("TranslucencySortPriority"), Effective.TranslucencySortPriority, PlainComponent->GetTranslucencySortPriority());
				ExpectSameAsPlain(TEXT("VisibleInReflections"), Effective.bVisibleInReflections, PlainComponent->GetVisibleInReflections());
				ExpectSameAsPlain(TEXT("VisibleInRayTracing"), Effective.bVisibleInRayTracing, PlainComponent->GetVisibleInRayTracing());
				ExpectSameAsPlain(TEXT("EvaluateWorldPositionOffset"), Effective.bEvaluateWorldPositionOffset, PlainComponent->GetEvaluateWorldPositionOffset());
				ExpectSameAsPlain(TEXT("WorldPositionOffsetDisableDistance"), Effective.WorldPositionOffsetDisableDistance, PlainComponent->GetWorldPositionOffsetDisableDistance());
				ExpectSameAsPlain(TEXT("LightingChannels"), GetLightingChannelMaskForStruct(Effective.LightingChannels), GetLightingChannelMaskForStruct(PlainComponent->GetLightingChannels()));
				ExpectSameAsPlain(TEXT("DetailMode"), static_cast<int64>(Effective.DetailMode.GetValue()), static_cast<int64>(PlainComponent->GetDetailMode()));
				ExpectSameAsPlain(TEXT("Visible"), Effective.bVisible, PlainComponent->IsVisible());
				ExpectSameAsPlain(TEXT("HiddenInGame"), Effective.bHiddenInGame, PlainComponent->GetHiddenInGame());

				// The scene fills in the proxy description as it creates the proxy, which the null scene never does.
				if (!UE::PackedMeshTests::CanInspectSceneProxies(*this))
				{
					return;
				}
				UE::PackedMeshTests::AddToScene(Packed, *World);
				AddToScene();
				TickWorldAndFlushRenderingCommands(1);
				const FPrimitiveSceneProxy* BatchProxy = UE::PackedMeshTests::GetBatchSceneProxy(*Packed.MeshComponent, 0);
				const FPrimitiveSceneProxy* PlainProxy = GetFirstSceneProxy(*PlainComponent);
				ENTITY_TEST_NOT_NULL(TEXT("The batch has a proxy"), BatchProxy);
				ENTITY_TEST_NOT_NULL(TEXT("The plain mesh has a proxy"), PlainProxy);
				ExpectSameAsPlain(TEXT("Proxy CastsContactShadow"), BatchProxy->CastsContactShadow(), PlainProxy->CastsContactShadow());
			});

			// A producer baking a part edited away from its defaults copies the part's values into its descriptor, so the
			// batch keeps rendering as the part did, on either side of the class default, under an untouched packed component.
			It("RendersABatchBakedFromAnEditedPartAsThatPartRendersItsMesh", [this]()
			{
				verse::mesh_component* Part = NewObject<verse::mesh_component>(World, NAME_None, RF_Transient);
				Part->SetCastContactShadow(true);
				Part->SetCastShadow(false);
				Part->SetTranslucencySortPriority(3);
				Part->SetMaxDrawDistance(3000.0);
				Part->SetEvaluateWorldPositionOffset(false);
				Part->SetWorldPositionOffsetDisableDistance(1500);
				FSoftISMComponentDescriptor PartDescriptor = FPackedMeshBuildInput::MakeDefaultDescriptor();
				UE::SceneGraph::PackedMesh::CopyComponentValuesToDescriptor(*Part, PartDescriptor);

				UPackedMesh* PackedMesh = nullptr;
				verse::mesh_component* MeshComponent = MakeSingleBatchEntity(CubeMesh, PartDescriptor, 0, PackedMesh);
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), MeshComponent);
				ENTITY_TEST_EQUAL(TEXT("One batch"), 1, PackedMesh->Batches.Num());

				FSoftISMComponentDescriptor Effective;
				UE::SceneGraph::PackedMesh::ComputeEffectiveDescriptor(*MeshComponent, PackedMesh->Batches[0].Descriptor, Effective);
				ENTITY_TEST_TRUE(TEXT("The contact shadow the part turned on is kept"), Effective.bCastContactShadow);
				ENTITY_TEST_FALSE(TEXT("The shadow the part turned off stays off"), Effective.bCastShadow);
				ENTITY_TEST_EQUAL(TEXT("The part's sort priority is kept"), 3, Effective.TranslucencySortPriority);
				ENTITY_TEST_EQUAL(TEXT("The part's max draw distance is kept as the instance end cull distance"), 3000, Effective.InstanceEndCullDistance);
				ENTITY_TEST_FALSE(TEXT("The part's disabled WPO is kept"), Effective.bEvaluateWorldPositionOffset);
				ENTITY_TEST_EQUAL(TEXT("The part's WPO disable distance is kept"), 1500, Effective.WorldPositionOffsetDisableDistance);
				ENTITY_TEST_EQUAL(TEXT("A value the part left alone keeps the mesh_component default"), Part->GetReceivesDecals(), static_cast<bool>(Effective.bReceivesDecals));

				// Overriding WPO settings via the Verse setter updates the component and overrides the batch descriptor values.
				MeshComponent->SetWorldPositionOffsetDisableDistanceInternal(Eaccessor{}, 2500);
				ENTITY_TEST_EQUAL(TEXT("Verse getter returns the updated WPO disable distance"), int64(2500), MeshComponent->GetWorldPositionOffsetDisableDistanceInternal(Eaccessor{}));
				UE::SceneGraph::PackedMesh::ComputeEffectiveDescriptor(*MeshComponent, PackedMesh->Batches[0].Descriptor, Effective);
				ENTITY_TEST_EQUAL(TEXT("Component WPO disable distance overrides the batch value"), 2500, Effective.WorldPositionOffsetDisableDistance);

				// Turning EvaluateWorldPositionOffset off on the carrying component overrides a batch whose WPO is enabled.
				FSoftISMComponentDescriptor WpoEnabledBatch = FPackedMeshBuildInput::MakeDefaultDescriptor();
				WpoEnabledBatch.bEvaluateWorldPositionOffset = true;
				MeshComponent->SetEvaluateWorldPositionOffset(false);
				UE::SceneGraph::PackedMesh::ComputeEffectiveDescriptor(*MeshComponent, WpoEnabledBatch, Effective);
				ENTITY_TEST_FALSE(TEXT("Component EvaluateWorldPositionOffset=false overrides a WPO-enabled batch"), Effective.bEvaluateWorldPositionOffset);
				MeshComponent->SetEvaluateWorldPositionOffset(true);

				// A negative write via the Verse setter clamps to 0 (matching class default) and leaves the batch's distance intact.
				MeshComponent->SetWorldPositionOffsetDisableDistanceInternal(Eaccessor{}, -10);
				ENTITY_TEST_EQUAL(TEXT("Verse getter returns clamped 0 after negative write"), int64(0), MeshComponent->GetWorldPositionOffsetDisableDistanceInternal(Eaccessor{}));
				UE::SceneGraph::PackedMesh::ComputeEffectiveDescriptor(*MeshComponent, PackedMesh->Batches[0].Descriptor, Effective);
				ENTITY_TEST_EQUAL(TEXT("A negative Verse WPO disable distance clamps to default and keeps the batch value"), 1500, Effective.WorldPositionOffsetDisableDistance);

				// A negative raw backing value (e.g. from deserialization) also clamps to 0 and leaves the batch's distance intact.
				const FName WpoDisableDistanceName = ::Verse::Names::VersePropToUEFName(TEXT("WorldPositionOffsetDisableDistanceInternal"));
				FInt64Property* WpoDisableDistanceProperty = CastField<FInt64Property>(MeshComponent->GetClass()->FindPropertyByName(WpoDisableDistanceName));
				ENTITY_TEST_NOT_NULL(TEXT("mesh_component has a WorldPositionOffsetDisableDistanceInternal int64 field"), WpoDisableDistanceProperty);
				WpoDisableDistanceProperty->SetPropertyValue_InContainer(MeshComponent, static_cast<int64>(-10));
				UE::SceneGraph::PackedMesh::ComputeEffectiveDescriptor(*MeshComponent, PackedMesh->Batches[0].Descriptor, Effective);
				ENTITY_TEST_EQUAL(TEXT("A negative raw WPO disable distance matches default and keeps the batch value"), 1500, Effective.WorldPositionOffsetDisableDistance);
			});
		});

		Describe("Visibility", [this]()
		{
			BeforeEach([this]()
			{
				// Game and editor visibility only diverge in an editor world; the outer BeforeEach's game world
				// always draws with the game gate, which is not what this Describe is testing.
				TestContext = MakeUnique<FEntityTestHelpers::FEntityTestContext>(EWorldType::Editor);
				World = TestContext->TestWorld;
			});

			It("DrawsAVisibleBatchInTheEditor", [this]()
			{
				if (!UE::PackedMeshTests::CanInspectSceneProxies(*this))
				{
					return;
				}
				UPackedMesh* PackedMesh = nullptr;
				verse::mesh_component* MeshComponent = MakeSingleBatchEntity(CubeMesh, FSoftISMComponentDescriptor(), 0, PackedMesh);
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), MeshComponent);
				AddToScene();
				UE::PackedMeshTests::TickWorld(*World, 1);

				const FPrimitiveSceneProxy* Proxy = GetFirstSceneProxy(*MeshComponent);
				ENTITY_TEST_NOT_NULL(TEXT("Scene proxy created"), Proxy);
				ENTITY_TEST_TRUE(TEXT("A visible batch draws in game"), Proxy->IsDrawnInGame());
				ENTITY_TEST_TRUE(TEXT("A visible batch draws in the editor"), Proxy->IsDrawnInEditor());
			});

			It("HidesABatchAuthoredInvisibleInTheEditorToo", [this]()
			{
				if (!UE::PackedMeshTests::CanInspectSceneProxies(*this))
				{
					return;
				}
				FSoftISMComponentDescriptor Descriptor;
				Descriptor.bVisible = false;
				UPackedMesh* PackedMesh = nullptr;
				verse::mesh_component* MeshComponent = MakeSingleBatchEntity(CubeMesh, Descriptor, 0, PackedMesh);
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), MeshComponent);
				AddToScene();
				UE::PackedMeshTests::TickWorld(*World, 1);

				const FPrimitiveSceneProxy* Proxy = GetFirstSceneProxy(*MeshComponent);
				ENTITY_TEST_NOT_NULL(TEXT("Scene proxy created"), Proxy);
				ENTITY_TEST_FALSE(TEXT("An invisible batch does not draw in game"), Proxy->IsDrawnInGame());
				ENTITY_TEST_FALSE(TEXT("An invisible batch does not draw in the editor viewport either"), Proxy->IsDrawnInEditor());
			});
		});

		Describe("EditorRenderState", [this]()
		{
			It("AppliesSelectionAndLevelInstanceEditingStateToEveryBatchAndToOnesCreatedByARebuildInPlace", [this]()
			{
				if (!UE::PackedMeshTests::CanInspectSceneProxies(*this))
				{
					return;
				}
				UPackedMesh* PackedMesh = nullptr;
				verse::mesh_component* MeshComponent = MakePackedMeshEntity(2, 2, PackedMesh);
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), MeshComponent);
				AddToScene();
				TickWorldAndFlushRenderingCommands(2);

				const auto IsSelectedAndTinted = [](const FPrimitiveSceneProxy& Proxy)
				{
					return Proxy.IsSelected() && Proxy.IsEditingLevelInstanceChild();
				};
				const int32 NumBatches = CountPrimitives(*MeshComponent);
				ENTITY_TEST_TRUE(TEXT("More than one batch to spread the assertion across"), NumBatches > 1);
				ENTITY_TEST_EQUAL(TEXT("No batch starts out selected or tinted"), 0, CountPrimitivesWhere(*MeshComponent, IsSelectedAndTinted));

				MeshComponent->SetRenderAsSelected(true);
				MeshComponent->SetLevelInstanceEditingState(true);
				// Both push onto the proxy through an enqueued render command rather than applying inline, so the change is
				// only observable on the proxy once the rendering thread has run that command.
				TickWorldAndFlushRenderingCommands(2);
				ENTITY_TEST_EQUAL(TEXT("Every existing batch picks up the selection and level-instance tint"), NumBatches, CountPrimitivesWhere(*MeshComponent, IsSelectedAndTinted));

				// A rebuild in place replaces every batch, which starts out unselected and untinted on its own unless the
				// component reapplies what it last set.
				FPackedMeshBuildInput NewInput;
				FPackedMeshBuildInput::FInstance& Instance = NewInput.Instances.AddDefaulted_GetRef();
				Instance.Mesh = CubeMesh;
				Instance.Transform = FTransform::Identity;
				ENTITY_TEST_TRUE(TEXT("The rebuild succeeds"), FPackedMeshBuilder::RebuildInPlace(NewInput, *PackedMesh));
				TickWorldAndFlushRenderingCommands(2);

				const int32 NumBatchesAfterRebuild = CountPrimitives(*MeshComponent);
				ENTITY_TEST_TRUE(TEXT("The rebuilt packed mesh still has a batch to check"), NumBatchesAfterRebuild > 0);
				ENTITY_TEST_EQUAL(TEXT("The rebuilt batch also carries the selection and level-instance tint"), NumBatchesAfterRebuild, CountPrimitivesWhere(*MeshComponent, IsSelectedAndTinted));
			});

#if MESH_DRAW_COMMAND_STATS
			It("ForwardsTheMeshDrawCommandStatsCategoryToEveryBatchAndToOnesCreatedByARebuildInPlace", [this]()
			{
				if (!UE::PackedMeshTests::CanInspectSceneProxies(*this))
				{
					return;
				}
				const FName Category(TEXT("PackedMeshRenderTests"));
				UPackedMesh* PackedMesh = nullptr;
				verse::mesh_component* MeshComponent = MakePackedMeshEntity(2, 2, PackedMesh);
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), MeshComponent);
				AddToScene();
				TickWorldAndFlushRenderingCommands(2);

				const auto HasCategory = [&Category](const FPrimitiveSceneProxy& Proxy)
				{
					return Proxy.GetMeshDrawCommandStatsCategory() == Category;
				};
				const int32 NumBatches = CountPrimitives(*MeshComponent);
				ENTITY_TEST_TRUE(TEXT("More than one batch to spread the assertion across"), NumBatches > 1);
				ENTITY_TEST_EQUAL(TEXT("No batch starts out carrying the category"), 0, CountPrimitivesWhere(*MeshComponent, HasCategory));

				MeshComponent->SetMeshDrawCommandStatsCategory(Category);
				TickWorldAndFlushRenderingCommands(2);
				ENTITY_TEST_EQUAL(TEXT("Every existing batch carries the category"), NumBatches, CountPrimitivesWhere(*MeshComponent, HasCategory));

				// A rebuild in place replaces every batch, which starts out uncategorized on its own unless the component
				// reapplies what it last set.
				FPackedMeshBuildInput NewInput;
				FPackedMeshBuildInput::FInstance& Instance = NewInput.Instances.AddDefaulted_GetRef();
				Instance.Mesh = CubeMesh;
				Instance.Transform = FTransform::Identity;
				ENTITY_TEST_TRUE(TEXT("The rebuild succeeds"), FPackedMeshBuilder::RebuildInPlace(NewInput, *PackedMesh));
				TickWorldAndFlushRenderingCommands(2);

				const int32 NumBatchesAfterRebuild = CountPrimitives(*MeshComponent);
				ENTITY_TEST_TRUE(TEXT("The rebuilt packed mesh still has a batch to check"), NumBatchesAfterRebuild > 0);
				ENTITY_TEST_EQUAL(TEXT("The rebuilt batch also carries the category"), NumBatchesAfterRebuild, CountPrimitivesWhere(*MeshComponent, HasCategory));
			});
#endif // MESH_DRAW_COMMAND_STATS
		});

		Describe("Ticking", [this]()
		{
			It("AdvancesGFrameCounterOnceForEachRequestedFrame", [this]()
			{
				// Tick functions such as the batch's execution graph sync run once per frame counter change: a helper
				// that ticks the world without moving GFrameCounter forward would silently no-op every frame after the first.
				const uint64 StartingFrameCounter = GFrameCounter;
				UE::PackedMeshTests::TickWorld(*World, 3);
				ENTITY_TEST_EQUAL(TEXT("GFrameCounter advances once per requested frame"), StartingFrameCounter + 3, GFrameCounter);
			});
		});

		// The component's own detail mode is left at its Low default in the first two specs, so the component stays in the
		// world at every scalability level and only the per-batch gate decides.
		Describe("DetailMode", [this]()
		{
			It("CreatesTheProxyOfAGatedBatchWhenScalabilityRises", [this]()
			{
				if (!UE::PackedMeshTests::CanInspectSceneProxies(*this))
				{
					return;
				}
				SetWorldDetailMode(DM_Low);
				FSoftISMComponentDescriptor Descriptor;
				Descriptor.DetailMode = DM_High;
				UPackedMesh* PackedMesh = nullptr;
				verse::mesh_component* MeshComponent = MakeSingleBatchEntity(CubeMesh, Descriptor, 0, PackedMesh);
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), MeshComponent);
				ENTITY_TEST_TRUE(TEXT("The batch carries the authored detail mode"), PackedMesh->Batches[0].Descriptor.DetailMode == DM_High);
				AddToScene();
				UE::PackedMeshTests::TickWorld(*World, 1);
				ENTITY_TEST_EQUAL(TEXT("One primitive"), 1, CountPrimitives(*MeshComponent));
				ENTITY_TEST_NULL(TEXT("A high detail batch has no proxy at low detail"), GetFirstSceneProxy(*MeshComponent));

				SetWorldDetailMode(DM_Epic);
				UE::PackedMeshTests::TickWorld(*World, 1);
				ENTITY_TEST_NOT_NULL(TEXT("Raising scalability creates the proxy"), GetFirstSceneProxy(*MeshComponent));
			});

			It("DropsTheProxyWhenScalabilityFallsAndRestoresItWhenItRisesAgain", [this]()
			{
				if (!UE::PackedMeshTests::CanInspectSceneProxies(*this))
				{
					return;
				}
				SetWorldDetailMode(DM_Epic);
				FSoftISMComponentDescriptor Descriptor;
				Descriptor.DetailMode = DM_High;
				UPackedMesh* PackedMesh = nullptr;
				verse::mesh_component* MeshComponent = MakeSingleBatchEntity(CubeMesh, Descriptor, 0, PackedMesh);
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), MeshComponent);
				AddToScene();
				UE::PackedMeshTests::TickWorld(*World, 1);
				ENTITY_TEST_NOT_NULL(TEXT("A high detail batch has a proxy at epic detail"), GetFirstSceneProxy(*MeshComponent));

				SetWorldDetailMode(DM_Low);
				UE::PackedMeshTests::TickWorld(*World, 1);
				ENTITY_TEST_NULL(TEXT("Lowering scalability drops the proxy"), GetFirstSceneProxy(*MeshComponent));

				SetWorldDetailMode(DM_Epic);
				UE::PackedMeshTests::TickWorld(*World, 1);
				ENTITY_TEST_NOT_NULL(TEXT("Raising scalability again brings the proxy back"), GetFirstSceneProxy(*MeshComponent));
			});

			It("FollowsTheComponentDetailModeWhileTheComponentStaysInTheWorld", [this]()
			{
				if (!UE::PackedMeshTests::CanInspectSceneProxies(*this))
				{
					return;
				}
				SetWorldDetailMode(DM_Medium);
				FSoftISMComponentDescriptor Descriptor;
				Descriptor.DetailMode = DM_High;
				UPackedMesh* PackedMesh = nullptr;
				verse::mesh_component* MeshComponent = MakeSingleBatchEntity(CubeMesh, Descriptor, 0, PackedMesh);
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), MeshComponent);
				AddToScene();
				UE::PackedMeshTests::TickWorld(*World, 1);
				ENTITY_TEST_NULL(TEXT("A high detail batch has no proxy at medium detail"), GetFirstSceneProxy(*MeshComponent));

				// Medium passes the component-wide gate too, so the component stays in the world; the changed component
				// property overrides the batch's detail mode.
				MeshComponent->SetDetailMode(Edetail_mode::Medium);
				UE::PackedMeshTests::TickWorld(*World, 1);
				ENTITY_TEST_NOT_NULL(TEXT("The component's medium detail mode lets the batch draw at medium detail"), GetFirstSceneProxy(*MeshComponent));
			});

			It("FollowsTheComponentDetailModeWhenTheComponentReentersTheWorld", [this]()
			{
				if (!UE::PackedMeshTests::CanInspectSceneProxies(*this))
				{
					return;
				}
				SetWorldDetailMode(DM_Medium);
				FSoftISMComponentDescriptor Descriptor;
				Descriptor.DetailMode = DM_High;
				UPackedMesh* PackedMesh = nullptr;
				verse::mesh_component* MeshComponent = MakeSingleBatchEntity(CubeMesh, Descriptor, 0, PackedMesh);
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), MeshComponent);
				AddToScene();
				UE::PackedMeshTests::TickWorld(*World, 1);
				ENTITY_TEST_NULL(TEXT("A high detail batch has no proxy at medium detail"), GetFirstSceneProxy(*MeshComponent));

				// Epic fails the component-wide gate at medium detail and takes the component out of the world; Medium
				// brings it back with every batch re-added.
				MeshComponent->SetDetailMode(Edetail_mode::Epic);
				UE::PackedMeshTests::TickWorld(*World, 1);
				ENTITY_TEST_NULL(TEXT("No proxy while the component is out of the world"), GetFirstSceneProxy(*MeshComponent));
				MeshComponent->SetDetailMode(Edetail_mode::Medium);
				UE::PackedMeshTests::TickWorld(*World, 1);
				ENTITY_TEST_NOT_NULL(TEXT("The re-added batch is gated on the component's current detail mode"), GetFirstSceneProxy(*MeshComponent));
			});

			// The component's detail mode only gates rendering, as it always did for the rigid body of a static mesh
			// component, so the batch bodies must outlive every proxy it takes away.
			It("KeepsTheBodiesOfAComponentRegisteredBelowItsOwnDetailMode", [this]()
			{
				SetWorldDetailMode(DM_Low);
				UPackedMesh* PackedMesh = nullptr;
				verse::mesh_component* MeshComponent = MakePackedMeshEntity(3, 0, PackedMesh);
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), MeshComponent);
				MeshComponent->SetDetailMode(Edetail_mode::High);
				AddToScene();
				UE::PackedMeshTests::TickWorld(*World, 2);
				ENTITY_TEST_NULL(TEXT("The component's detail mode keeps the batch out of the scene at low detail"), GetFirstSceneProxy(*MeshComponent));
				ENTITY_TEST_TRUE(TEXT("A sweep hits the component anyway"), IsHitAt(*MeshComponent, FVector2D(0.0, 0.0)));
				ENTITY_TEST_EQUAL(TEXT("Every instance has its body"), 3, CountBatchBodiesAt(FVector2D(0.0, 0.0)));
			});

			// The component's detail mode only gates rendering, so a dedicated server, which never creates a batch
			// render state, still gets every body.
			It("KeepsTheBodiesOfAComponentRegisteredBelowItsOwnDetailModeOnADedicatedServer", [this]()
			{
				// A world without a net driver only reports the dedicated server net mode as a play-in-editor world.
				const TEnumAsByte<EWorldType::Type> PreviousWorldType = World->WorldType;
				World->WorldType = EWorldType::PIE;
				World->SetPlayInEditorInitialNetMode(NM_DedicatedServer);
				ON_SCOPE_EXIT
				{
					World->SetPlayInEditorInitialNetMode(NM_Standalone);
					World->WorldType = PreviousWorldType;
				};
				ENTITY_TEST_TRUE(TEXT("The world runs as a dedicated server"), World->GetNetMode() == NM_DedicatedServer);

				SetWorldDetailMode(DM_Low);
				UPackedMesh* PackedMesh = nullptr;
				verse::mesh_component* MeshComponent = MakePackedMeshEntity(3, 0, PackedMesh);
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), MeshComponent);
				MeshComponent->SetDetailMode(Edetail_mode::High);
				AddToScene();
				UE::PackedMeshTests::TickWorld(*World, 2);
				ENTITY_TEST_EQUAL(TEXT("A dedicated server creates no batch render state"), 0, CountPrimitives(*MeshComponent));
				ENTITY_TEST_TRUE(TEXT("A sweep hits the component regardless of the detail mode mismatch"), IsHitAt(*MeshComponent, FVector2D(0.0, 0.0)));
				ENTITY_TEST_EQUAL(TEXT("Every instance has its body on a dedicated server"), 3, CountBatchBodiesAt(FVector2D(0.0, 0.0)));
			});

			It("KeepsTheBodiesWhileScalabilityFallsBelowTheComponentDetailModeAndRisesAgain", [this]()
			{
				if (!UE::PackedMeshTests::CanInspectSceneProxies(*this))
				{
					return;
				}
				SetWorldDetailMode(DM_Epic);
				UPackedMesh* PackedMesh = nullptr;
				verse::mesh_component* MeshComponent = MakePackedMeshEntity(3, 0, PackedMesh);
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), MeshComponent);
				MeshComponent->SetDetailMode(Edetail_mode::High);
				AddToScene();
				UE::PackedMeshTests::TickWorld(*World, 2);
				ENTITY_TEST_NOT_NULL(TEXT("The batch draws at epic detail"), GetFirstSceneProxy(*MeshComponent));
				ENTITY_TEST_EQUAL(TEXT("Every instance has its body at epic detail"), 3, CountBatchBodiesAt(FVector2D(0.0, 0.0)));

				SetWorldDetailMode(DM_Low);
				UE::PackedMeshTests::TickWorld(*World, 2);
				ENTITY_TEST_NULL(TEXT("Lowering scalability below the component's detail mode drops the proxy"), GetFirstSceneProxy(*MeshComponent));
				ENTITY_TEST_TRUE(TEXT("A sweep still hits the component"), IsHitAt(*MeshComponent, FVector2D(0.0, 0.0)));
				ENTITY_TEST_EQUAL(TEXT("Every body survives the scalability drop"), 3, CountBatchBodiesAt(FVector2D(0.0, 0.0)));

				SetWorldDetailMode(DM_Epic);
				UE::PackedMeshTests::TickWorld(*World, 2);
				ENTITY_TEST_NOT_NULL(TEXT("Raising scalability again brings the proxy back"), GetFirstSceneProxy(*MeshComponent));
				ENTITY_TEST_EQUAL(TEXT("The bodies are still there once the batch draws again"), 3, CountBatchBodiesAt(FVector2D(0.0, 0.0)));
			});

			It("KeepsTheBodiesWhenTheComponentDetailModeRisesAboveScalability", [this]()
			{
				if (!UE::PackedMeshTests::CanInspectSceneProxies(*this))
				{
					return;
				}
				SetWorldDetailMode(DM_Medium);
				UPackedMesh* PackedMesh = nullptr;
				verse::mesh_component* MeshComponent = MakePackedMeshEntity(3, 0, PackedMesh);
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), MeshComponent);
				AddToScene();
				UE::PackedMeshTests::TickWorld(*World, 2);
				ENTITY_TEST_NOT_NULL(TEXT("The batch draws at medium detail"), GetFirstSceneProxy(*MeshComponent));

				MeshComponent->SetDetailMode(Edetail_mode::Epic);
				UE::PackedMeshTests::TickWorld(*World, 2);
				ENTITY_TEST_NULL(TEXT("An epic component detail mode takes the batch out of the scene at medium detail"), GetFirstSceneProxy(*MeshComponent));
				ENTITY_TEST_TRUE(TEXT("A sweep still hits the component"), IsHitAt(*MeshComponent, FVector2D(0.0, 0.0)));
				ENTITY_TEST_EQUAL(TEXT("Every body survives the component's detail mode change"), 3, CountBatchBodiesAt(FVector2D(0.0, 0.0)));
			});

			It("RemovesTheBodiesOfAComponentGatedOutOfRenderingWhileItIsDisabled", [this]()
			{
				SetWorldDetailMode(DM_Low);
				UPackedMesh* PackedMesh = nullptr;
				verse::mesh_component* MeshComponent = MakePackedMeshEntity(3, 0, PackedMesh);
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), MeshComponent);
				MeshComponent->SetDetailMode(Edetail_mode::High);
				AddToScene();
				UE::PackedMeshTests::TickWorld(*World, 2);
				ENTITY_TEST_EQUAL(TEXT("Every instance has its body while enabled"), 3, CountBatchBodiesAt(FVector2D(0.0, 0.0)));

				MeshComponent->Disable();
				UE::PackedMeshTests::TickWorld(*World, 2);
				ENTITY_TEST_FALSE(TEXT("Disabling the component removes its bodies"), IsHitAt(*MeshComponent, FVector2D(0.0, 0.0)));

				MeshComponent->Enable();
				UE::PackedMeshTests::TickWorld(*World, 2);
				ENTITY_TEST_EQUAL(TEXT("Enabling it again brings every body back"), 3, CountBatchBodiesAt(FVector2D(0.0, 0.0)));
			});

			It("RecreatesTheBodiesOfAComponentGatedOutOfRenderingWhenItsPackedMeshIsRebuiltInPlace", [this]()
			{
				SetWorldDetailMode(DM_Low);
				UPackedMesh* PackedMesh = nullptr;
				verse::mesh_component* MeshComponent = MakePackedMeshEntity(3, 0, PackedMesh);
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), MeshComponent);
				MeshComponent->SetDetailMode(Edetail_mode::High);
				AddToScene();
				UE::PackedMeshTests::TickWorld(*World, 2);
				ENTITY_TEST_EQUAL(TEXT("Every instance of the first bake has its body"), 3, CountBatchBodiesAt(FVector2D(0.0, 0.0)));

				FPackedMeshBuildInput NewInput;
				FPackedMeshBuildInput::FInstance& Instance = NewInput.Instances.AddDefaulted_GetRef();
				Instance.Mesh = CubeMesh;
				Instance.Transform = FTransform(FQuat::Identity, FVector(0.0, 1000.0, 0.0));
				ENTITY_TEST_TRUE(TEXT("The rebuild succeeds"), FPackedMeshBuilder::RebuildInPlace(NewInput, *PackedMesh));
				UE::PackedMeshTests::TickWorld(*World, 2);

				ENTITY_TEST_NULL(TEXT("The rebuilt batch stays out of the scene at low detail"), GetFirstSceneProxy(*MeshComponent));
				ENTITY_TEST_FALSE(TEXT("No body is left where the first bake had one"), IsHitAt(*MeshComponent, FVector2D(400.0, 0.0)));
				ENTITY_TEST_EQUAL(TEXT("The new bake's instance has its body"), 1, CountBatchBodiesAt(FVector2D(0.0, 1000.0)));
			});

			It("CreatesTheBodiesOfAComponentGatedOutOfRenderingWhosePartCompilesAtRegistration", [this]()
			{
				SetWorldDetailMode(DM_Low);
				UStaticMesh* Mesh = DuplicateObject<UStaticMesh>(CubeMesh, World, TEXT("SM_CompilingCube"));
				Mesh->SetFlags(RF_Transient);
				UE::PackedMeshTests::FinishBuild(Mesh);
				TArray<FTransform> Transforms;
				Transforms.Add(FTransform::Identity);
				Entity = NewObject<verse::entity>(World, NAME_None, RF_Transient);
				verse::mesh_component* MeshComponent = AttachMeshComponent(UE::PackedMeshTests::BuildPackedMesh(World, Mesh, Transforms));
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), MeshComponent);
				MeshComponent->SetDetailMode(Edetail_mode::High);

				// A batch render state that never entered the scene never registered as a dependent of its part, so no compile
				// completion reaches it, and nothing would create bodies deferred until then.
				Mesh->GetPartial<FStaticMeshEditorData>().GetSourceModel(0).BuildSettings.BuildScale3D = FVector(1.5, 1.5, 1.5);
				Mesh->PostEditChange();
				ENTITY_TEST_TRUE(TEXT("The part is compiling when the entity registers"), Mesh->IsCompiling());
				AddToScene();

				FStaticMeshCompilingManager::Get().FinishCompilation({ Mesh });
				UE::PackedMeshTests::TickWorld(*World, 2);
				ENTITY_TEST_NULL(TEXT("The component's detail mode keeps the batch out of the scene"), GetFirstSceneProxy(*MeshComponent));
				ENTITY_TEST_EQUAL(TEXT("The batch has its body once its part compiled"), 1, CountBatchBodiesAt(FVector2D(0.0, 0.0)));
			});

			It("RebuildsTheBodyOfAComponentGatedOutOfRenderingWhenItsPartIsEditedAfterRegistration", [this]()
			{
				SetWorldDetailMode(DM_Low);
				UStaticMesh* Mesh = DuplicateObject<UStaticMesh>(CubeMesh, World, TEXT("SM_ReeditedCube"));
				Mesh->SetFlags(RF_Transient);
				UE::PackedMeshTests::FinishBuild(Mesh);
				TArray<FTransform> Transforms;
				Transforms.Add(FTransform::Identity);
				Entity = NewObject<verse::entity>(World, NAME_None, RF_Transient);
				verse::mesh_component* MeshComponent = AttachMeshComponent(UE::PackedMeshTests::BuildPackedMesh(World, Mesh, Transforms));
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), MeshComponent);
				MeshComponent->SetDetailMode(Edetail_mode::High);
				AddToScene();
				UE::PackedMeshTests::TickWorld(*World, 2);
				ENTITY_TEST_NULL(TEXT("The batch stays out of the scene at low detail"), GetFirstSceneProxy(*MeshComponent));
				ENTITY_TEST_TRUE(TEXT("The body has the part's original extent"), IsHitAt(*MeshComponent, FVector2D(0.0, 0.0)));
				ENTITY_TEST_FALSE(TEXT("The body does not yet reach a point outside the original extent"), IsHitAt(*MeshComponent, FVector2D(90.0, 0.0)));

				// Nothing else touches collision settings or the physics scene here, so the body can only pick up the
				// resize if the batch render state fanned the compile completion out through the object cache: a
				// render state that never registers as a dependent of its part would miss the compile completion.
				Mesh->GetPartial<FStaticMeshEditorData>().GetSourceModel(0).BuildSettings.BuildScale3D = FVector(2.0, 2.0, 2.0);
				Mesh->PostEditChange();
				FStaticMeshCompilingManager::Get().FinishCompilation({ Mesh });
				UE::PackedMeshTests::TickWorld(*World, 2);

				ENTITY_TEST_TRUE(TEXT("The body now reaches the resized part's larger extent"), IsHitAt(*MeshComponent, FVector2D(90.0, 0.0)));
			});

			It("LeavesTheCollisionOfAStaticMeshComponentToItsRigidBodyAsTheControl", [this]()
			{
				if (!UE::PackedMeshTests::CanInspectSceneProxies(*this))
				{
					return;
				}
				// An ordinary mesh keeps its collision in its rigid body, which the detail mode never removed.
				SetWorldDetailMode(DM_Low);
				verse::mesh_component* MeshComponent = MakeStaticMeshEntity(CubeMesh);
				MeshComponent->SetDetailMode(Edetail_mode::High);
				AddToScene();
				UE::PackedMeshTests::TickWorld(*World, 2);
				ENTITY_TEST_NULL(TEXT("The static mesh draws nothing below its detail mode"), GetFirstSceneProxy(*MeshComponent));
				ENTITY_TEST_TRUE(TEXT("A sweep hits the static mesh anyway"), IsHitAt(*MeshComponent, FVector2D(0.0, 0.0)));

				SetWorldDetailMode(DM_Epic);
				UE::PackedMeshTests::TickWorld(*World, 2);
				ENTITY_TEST_NOT_NULL(TEXT("Raising scalability draws the static mesh"), GetFirstSceneProxy(*MeshComponent));

				SetWorldDetailMode(DM_Low);
				UE::PackedMeshTests::TickWorld(*World, 2);
				ENTITY_TEST_NULL(TEXT("Lowering it again drops the static mesh proxy"), GetFirstSceneProxy(*MeshComponent));
				ENTITY_TEST_TRUE(TEXT("The static mesh still collides"), IsHitAt(*MeshComponent, FVector2D(0.0, 0.0)));
			});

			It("RestoresTheWorldDetailModeCVarsValueAndPriorityExactly", [this]()
			{
				IConsoleVariable* DetailModeCVar = IConsoleManager::Get().FindConsoleVariable(TEXT("r.DetailMode"));
				const int32 OriginalValue = DetailModeCVar->GetInt();
				const EConsoleVariableFlags OriginalFlags = DetailModeCVar->GetFlags();

				SetWorldDetailMode(OriginalValue == DM_Low ? DM_Epic : DM_Low);
				ENTITY_TEST_TRUE(TEXT("SetWorldDetailMode raises the CVar to SetByCode priority"), (DetailModeCVar->GetFlags() & ECVF_SetByMask) == ECVF_SetByCode);

				RestoreWorldDetailMode();
				ENTITY_TEST_EQUAL(TEXT("Restoring puts the original value back"), OriginalValue, DetailModeCVar->GetInt());
				ENTITY_TEST_TRUE(TEXT("Restoring puts the original priority back too, not just the value"), DetailModeCVar->GetFlags() == OriginalFlags);

				// A later scoped override, such as an FScopedCVar, falls back through the history when it ends, so the
				// restore must not have left a code-priority entry there.
				const FName ScopedTag("PackedMeshRenderSpec");
				DetailModeCVar->Set(OriginalValue == DM_Low ? DM_Epic : DM_Low, ECVF_SetByTemp, ScopedTag);
				DetailModeCVar->Unset(ECVF_SetByTemp, ScopedTag);
				ENTITY_TEST_EQUAL(TEXT("A scoped override ending after the restore falls back to the original value"), OriginalValue, DetailModeCVar->GetInt());
				ENTITY_TEST_TRUE(TEXT("A scoped override ending after the restore falls back to the original priority"), (DetailModeCVar->GetFlags() & ECVF_SetByMask) == (OriginalFlags & ECVF_SetByMask));
			});
		});

		Describe("Overlay", [this]()
		{
			It("UploadsPerInstanceCustomDataWhenTheOverlayIsItsOnlyReader", [this]()
			{
				if (!UE::PackedMeshTests::CanInspectSceneProxies(*this))
				{
					return;
				}
				UMaterial* Overlay = MakePerInstanceCustomDataMaterial();
				ENTITY_TEST_NOT_NULL(TEXT("Overlay material created"), Overlay);
				ENTITY_TEST_TRUE(TEXT("The overlay reads per-instance custom data"), Overlay->GetCachedExpressionData().bHasPerInstanceCustomData);
				ENTITY_TEST_FALSE(TEXT("The cube material does not"), CubeMesh->GetMaterial(0)->GetCachedExpressionData().bHasPerInstanceCustomData);

				FSoftISMComponentDescriptor Descriptor;
				Descriptor.OverlayMaterial = Overlay;
				UPackedMesh* PackedMesh = nullptr;
				verse::mesh_component* MeshComponent = MakeSingleBatchEntity(CubeMesh, Descriptor, 1, PackedMesh);
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), MeshComponent);
				ENTITY_TEST_EQUAL(TEXT("One batch"), 1, PackedMesh->Batches.Num());
				ENTITY_TEST_TRUE(TEXT("The batch carries the overlay"), PackedMesh->Batches[0].OverlayMaterial == Overlay);
				ENTITY_TEST_EQUAL(TEXT("One custom data float per instance"), 1, PackedMesh->Batches[0].NumCustomDataFloats);
				AddToScene();

				ENTITY_TEST_EQUAL(TEXT("One primitive"), 1, CountPrimitives(*MeshComponent));
				UE::PackedMeshTests::ForEachPrimitive(*MeshComponent, [this, Overlay](IPrimitiveComponent& Primitive)
				{
					const FPrimitiveSceneProxy* Proxy = Primitive.GetSceneProxy();
					ENTITY_TEST_NOT_NULL(TEXT("Scene proxy created"), Proxy);
					const FInstanceSceneDataBuffers* InstanceBuffers = Proxy->GetInstanceSceneDataBuffers();
					ENTITY_TEST_NOT_NULL(TEXT("Instance buffers uploaded"), InstanceBuffers);
					ENTITY_TEST_TRUE(TEXT("The instance buffers carry the custom data the overlay reads"), InstanceBuffers->GetFlags().bHasPerInstanceCustomData);
					ENTITY_TEST_EQUAL(TEXT("One custom data float per instance uploaded"), 1, InstanceBuffers->GetNumCustomDataFloats());

					TArray<UMaterialInterface*> UsedMaterials;
					Primitive.GetUsedMaterials(UsedMaterials);
					ENTITY_TEST_TRUE(TEXT("Used materials include the overlay"), UsedMaterials.Contains(Overlay));
				});
			});
		});

		Describe("PSOPrecache", [this]()
		{
			It("RequestsEverySlotMaterialAndTheOverlayWithTheBatchFlags", [this]()
			{
				if (!UE::PackedMeshTests::CanInspectSceneProxies(*this))
				{
					return;
				}
				UStaticMesh* SlottedMesh = UE::PackedMeshTests::MakeSlottedMesh(*World, TEXT("PSOSlottedMesh"), CubeMesh->GetMaterial(0), SphereMesh->GetMaterial(0), UMaterial::GetDefaultMaterial(MD_Surface));
				ENTITY_TEST_NOT_NULL(TEXT("Slotted mesh built"), SlottedMesh);
				UMaterial* Overlay = MakePerInstanceCustomDataMaterial();
				ENTITY_TEST_NOT_NULL(TEXT("Overlay material created"), Overlay);

				// Authored on the batch only. The component leaves each of these at its class default, so the effective
				// descriptor keeps the batch values, which the component-wide getters do not report.
				FSoftISMComponentDescriptor Descriptor;
				Descriptor.OverlayMaterial = Overlay;
				Descriptor.bCastShadowAsTwoSided = true;
				Descriptor.bRenderCustomDepth = true;
				Descriptor.bReverseCulling = true;
				UPackedMesh* PackedMesh = nullptr;
				verse::mesh_component* MeshComponent = MakeSingleBatchEntity(SlottedMesh, Descriptor, 0, PackedMesh);
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), MeshComponent);
				ENTITY_TEST_EQUAL(TEXT("One batch"), 1, PackedMesh->Batches.Num());

				// PSO precaching runs once the component is initialized, before it is ever added to the scene.
				FEntityAutomationAccess::NotifyInitialize(Entity, World);
				FMaterialInterfacePSOPrecacheParamsList Requests;
				UE::SceneGraph::PackedMesh::CollectBatchPSOPrecacheData(*MeshComponent, 0, Requests);
				FEntityAutomationAccess::NotifyAddedToScene(Entity, World);

				const int32 NumSlots = SlottedMesh->GetStaticMaterials().Num();
				ENTITY_TEST_EQUAL(TEXT("Three slots"), 3, NumSlots);
				ENTITY_TEST_EQUAL(TEXT("One request per slot plus one for the overlay"), NumSlots + 1, Requests.Num());

				const FPrimitiveSceneProxy* Proxy = GetFirstSceneProxy(*MeshComponent);
				ENTITY_TEST_NOT_NULL(TEXT("Scene proxy created"), Proxy);
				const FVertexFactoryType* ExpectedVertexFactoryType = GetProxyVertexFactoryType(*Proxy);
				for (const FMaterialInterfacePSOPrecacheParams& Request : Requests)
				{
					ENTITY_TEST_EQUAL(TEXT("One vertex factory per request"), 1, Request.VertexFactoryDataList.Num());
					ENTITY_TEST_TRUE(TEXT("Requested with the vertex factory the proxy draws with"), Request.VertexFactoryDataList[0].VertexFactoryType == ExpectedVertexFactoryType);
					ENTITY_TEST_TRUE(TEXT("Two-sided shadow casting from the batch"), Request.PSOPrecacheParams.bCastShadowAsTwoSided != 0);
					ENTITY_TEST_TRUE(TEXT("Custom depth from the batch"), Request.PSOPrecacheParams.bRenderCustomDepth != 0);
					ENTITY_TEST_TRUE(TEXT("Reverse culling from the batch"), Request.PSOPrecacheParams.bReverseCulling != 0);
					ENTITY_TEST_TRUE(TEXT("Static mobility, like the batch primitive"), !Request.PSOPrecacheParams.IsMoveable());
				}

				for (int32 SlotIndex = 0; SlotIndex < NumSlots; ++SlotIndex)
				{
					UMaterialInterface* SlotMaterial = UE::PackedMeshTests::GetRenderedSlotMaterial(*MeshComponent, 0, SlotIndex);
					ENTITY_TEST_NOT_NULL(TEXT("Slot renders a material"), SlotMaterial);
					ENTITY_TEST_TRUE(TEXT("The material each slot renders is requested"), Requests.ContainsByPredicate([SlotMaterial](const FMaterialInterfacePSOPrecacheParams& Request) { return Request.MaterialInterface == SlotMaterial; }));
				}

				const FMaterialInterfacePSOPrecacheParams* OverlayRequest = Requests.FindByPredicate([Overlay](const FMaterialInterfacePSOPrecacheParams& Request) { return Request.MaterialInterface == Overlay; });
				ENTITY_TEST_NOT_NULL(TEXT("The overlay is requested"), OverlayRequest);
				ENTITY_TEST_TRUE(TEXT("The overlay never casts shadows"), OverlayRequest->PSOPrecacheParams.bCastShadow == 0);
			});

			It("PrecachesForTheProxyANaniteMeshCreatesWhenCollectedBeforeTheSceneAdd", [this]()
			{
				if (!UE::PackedMeshTests::CanInspectSceneProxies(*this))
				{
					return;
				}
				UStaticMesh* NaniteCube = DuplicateObject<UStaticMesh>(CubeMesh, World, TEXT("NaniteCube"));
				NaniteCube->SetFlags(RF_Transient);
				NaniteCube->GetNaniteSettings().bEnabled = true;
				UE::PackedMeshTests::FinishBuild(NaniteCube);
				ENTITY_TEST_TRUE(TEXT("The duplicate built Nanite data"), NaniteCube->HasValidNaniteData());

				UPackedMesh* PackedMesh = nullptr;
				verse::mesh_component* MeshComponent = MakeSingleBatchEntity(NaniteCube, FSoftISMComponentDescriptor(), 0, PackedMesh);
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), MeshComponent);
				FEntityAutomationAccess::NotifyInitialize(Entity, World);
				FMaterialInterfacePSOPrecacheParamsList Requests;
				UE::SceneGraph::PackedMesh::CollectBatchPSOPrecacheData(*MeshComponent, 0, Requests);
				FEntityAutomationAccess::NotifyAddedToScene(Entity, World);

				const FPrimitiveSceneProxy* Proxy = GetFirstSceneProxy(*MeshComponent);
				ENTITY_TEST_NOT_NULL(TEXT("Scene proxy created"), Proxy);
				if (!Proxy->IsNaniteMesh())
				{
					AddInfo(TEXT("This RHI does not draw Nanite, so only the fallback vertex factory is checked; run with -dx12 to cover the Nanite one."));
				}
				ENTITY_TEST_EQUAL(TEXT("One request for the cube's slot"), 1, Requests.Num());
				ENTITY_TEST_EQUAL(TEXT("One vertex factory"), 1, Requests[0].VertexFactoryDataList.Num());
				ENTITY_TEST_TRUE(TEXT("Requested with the vertex factory the proxy draws with"), Requests[0].VertexFactoryDataList[0].VertexFactoryType == GetProxyVertexFactoryType(*Proxy));
			});
		});

		Describe("Lifetime", [this]()
		{
			It("UninitializesManyPackedMeshEntitiesInOneFrameWithoutARenderFlush", [this]()
			{
				if (!UE::PackedMeshTests::CanInspectSceneProxies(*this))
				{
					return;
				}
				constexpr int32 NumEntities = 16;
				UPackedMesh* PackedMesh = BuildPackedMesh(World, 1, 1);
				ENTITY_TEST_NOT_NULL(TEXT("Packed mesh built"), PackedMesh);
				ENTITY_TEST_EQUAL(TEXT("Two batches built"), 2, PackedMesh->Batches.Num());
				TArray<UE::PackedMeshTests::FPackedMeshEntity> Subjects = AddPackedMeshEntitiesToScene(PackedMesh, NumEntities);
				ENTITY_TEST_EQUAL(TEXT("Every entity registers both batches"), 2, CountPrimitives(*Subjects.Last().MeshComponent));
				UE::SceneGraph::PackedMesh::ReleaseRetiredBatchRenderStates();
				ENTITY_TEST_EQUAL(TEXT("Every state earlier specs retired has been freed"), 0, UE::SceneGraph::PackedMesh::GetNumRetiredBatchRenderStates());

				FRenderingThreadGate Gate;
				if (!Gate.IsHeld())
				{
					AddInfo(TEXT("No rendering thread: primitive removals run inline, so no batch is still exposed when its component uninitializes."));
				}
				for (UE::PackedMeshTests::FPackedMeshEntity& Subject : Subjects)
				{
					UE::PackedMeshTests::Shutdown(Subject, *World);
				}
				AddInfo(FString::Printf(TEXT("%d render flushes while %d packed mesh entities uninitialized"), Gate.GetNumFlushes(), NumEntities));
				ENTITY_TEST_EQUAL(TEXT("No render flush while the entities uninitialize"), 0, Gate.GetNumFlushes());
				if (Gate.IsHeld())
				{
					ENTITY_TEST_EQUAL(TEXT("Every batch whose removal is still queued is retired"), NumEntities * 2, UE::SceneGraph::PackedMesh::GetNumRetiredBatchRenderStates());
					UE::SceneGraph::PackedMesh::ReleaseRetiredBatchRenderStates();
					ENTITY_TEST_EQUAL(TEXT("A retired state is kept while its removal is still queued"), NumEntities * 2, UE::SceneGraph::PackedMesh::GetNumRetiredBatchRenderStates());
				}

				Gate.Open();
				FlushRenderingCommands();
				UE::SceneGraph::PackedMesh::ReleaseRetiredBatchRenderStates();
				ENTITY_TEST_EQUAL(TEXT("Every retired state is freed once the rendering thread ran the removals"), 0, UE::SceneGraph::PackedMesh::GetNumRetiredBatchRenderStates());
			});

			It("FreesRetiredStatesAfterTheWorldAndTheirComponentsAreGone", [this]()
			{
				if (!UE::PackedMeshTests::CanInspectSceneProxies(*this))
				{
					return;
				}
				constexpr int32 NumEntities = 4;
				UPackedMesh* PackedMesh = BuildPackedMesh(World, 1, 1);
				ENTITY_TEST_NOT_NULL(TEXT("Packed mesh built"), PackedMesh);
				TArray<UE::PackedMeshTests::FPackedMeshEntity> Subjects = AddPackedMeshEntitiesToScene(PackedMesh, NumEntities);
				TArray<TWeakObjectPtr<verse::mesh_component>> MeshComponents;
				for (const UE::PackedMeshTests::FPackedMeshEntity& Subject : Subjects)
				{
					MeshComponents.Add(Subject.MeshComponent);
				}
				UE::SceneGraph::PackedMesh::ReleaseRetiredBatchRenderStates();
				ENTITY_TEST_EQUAL(TEXT("No retired state before the entities uninitialize"), 0, UE::SceneGraph::PackedMesh::GetNumRetiredBatchRenderStates());

				// Without a rendering thread the removals run inline, so only the editor retires the batches instead of freeing them on the spot.
				bool bRetiredTheBatches = false;
				{
					FRenderingThreadGate Gate;
					for (UE::PackedMeshTests::FPackedMeshEntity& Subject : Subjects)
					{
						UE::PackedMeshTests::Shutdown(Subject, *World);
					}
					bRetiredTheBatches = Gate.IsHeld();
					if (bRetiredTheBatches)
					{
						ENTITY_TEST_EQUAL(TEXT("Every batch is retired"), NumEntities * 2, UE::SceneGraph::PackedMesh::GetNumRetiredBatchRenderStates());
					}
				}

				// PIE end and level unload tear the world down, components included, before the next frame frees what was retired.
				TestContext.Reset();
				World = nullptr;
				for (const TWeakObjectPtr<verse::mesh_component>& MeshComponent : MeshComponents)
				{
					ENTITY_TEST_FALSE(TEXT("The component is destroyed"), MeshComponent.IsValid(/*bEvenIfPendingKill=*/true));
				}
				if (bRetiredTheBatches)
				{
					ENTITY_TEST_EQUAL(TEXT("The retired states outlive their components"), NumEntities * 2, UE::SceneGraph::PackedMesh::GetNumRetiredBatchRenderStates());
				}

				UE::SceneGraph::PackedMesh::ReleaseRetiredBatchRenderStates();
				ENTITY_TEST_EQUAL(TEXT("Every retired state is freed without its component"), 0, UE::SceneGraph::PackedMesh::GetNumRetiredBatchRenderStates());
			});

			It("FreesEveryRetiredStateOnModuleShutdown", [this]()
			{
				if (!UE::PackedMeshTests::CanInspectSceneProxies(*this))
				{
					return;
				}
				constexpr int32 NumEntities = 4;
				UPackedMesh* PackedMesh = BuildPackedMesh(World, 1, 1);
				ENTITY_TEST_NOT_NULL(TEXT("Packed mesh built"), PackedMesh);
				TArray<UE::PackedMeshTests::FPackedMeshEntity> Subjects = AddPackedMeshEntitiesToScene(PackedMesh, NumEntities);

				FRenderingThreadGate Gate;
				for (UE::PackedMeshTests::FPackedMeshEntity& Subject : Subjects)
				{
					UE::PackedMeshTests::Shutdown(Subject, *World);
				}
				if (Gate.IsHeld())
				{
					ENTITY_TEST_EQUAL(TEXT("Every batch is retired"), NumEntities * 2, UE::SceneGraph::PackedMesh::GetNumRetiredBatchRenderStates());
				}

				UE::SceneGraph::PackedMesh::ReleaseAllRetiredBatchRenderStates();
				ENTITY_TEST_EQUAL(TEXT("Every retired state is freed, the flush having run its removal"), 0, UE::SceneGraph::PackedMesh::GetNumRetiredBatchRenderStates());
			});

			It("FreesTheStatesItDropsAfterModuleShutdownInsteadOfRetiringThem", [this]()
			{
				if (!UE::PackedMeshTests::CanInspectSceneProxies(*this))
				{
					return;
				}
				// No per-frame release runs once the module shut down, so a state retired after it would never be freed.
				constexpr int32 NumEntities = 2;
				UPackedMesh* PackedMesh = BuildPackedMesh(World, 1, 1);
				ENTITY_TEST_NOT_NULL(TEXT("Packed mesh built"), PackedMesh);
				TArray<UE::PackedMeshTests::FPackedMeshEntity> Subjects = AddPackedMeshEntitiesToScene(PackedMesh, NumEntities);
				UE::SceneGraph::PackedMesh::ReleaseRetiredBatchRenderStates();
				ENTITY_TEST_EQUAL(TEXT("No retired state before the module shuts down"), 0, UE::SceneGraph::PackedMesh::GetNumRetiredBatchRenderStates());

				UE::SceneGraph::PackedMesh::ShutdownRetiredBatchRenderStates();
				ON_SCOPE_EXIT
				{
					UE::SceneGraph::PackedMesh::ResetRetiredBatchRenderStatesShutdownForTest();
					UE::SceneGraph::PackedMesh::ReleaseAllRetiredBatchRenderStates();
				};
				FRenderingThreadGate Gate;
				if (!Gate.IsHeld())
				{
					AddInfo(TEXT("No rendering thread: primitive removals run inline, so no batch is still exposed when its component uninitializes."));
				}
				for (UE::PackedMeshTests::FPackedMeshEntity& Subject : Subjects)
				{
					UE::PackedMeshTests::Shutdown(Subject, *World);
				}
				ENTITY_TEST_EQUAL(TEXT("No state dropped after the module shut down is retired"), 0, UE::SceneGraph::PackedMesh::GetNumRetiredBatchRenderStates());
			});

			It("KeepsABatchWhosePSOPrecacheIsStillDeferredAndFreesItOnTheNextFrameOnceItRan", [this]()
			{
				// Inside a Verse transaction the precache runs on the batch only at commit, which a component initialized and
				// uninitialized in that transaction reaches with batches it already dropped. The editor never defers the
				// precache, so the pending mark is set by hand. Never added to the scene, no batch is held by the rendering thread.
				UPackedMesh* PackedMesh = BuildPackedMesh(World, 1, 1);
				ENTITY_TEST_NOT_NULL(TEXT("Packed mesh built"), PackedMesh);
				UE::PackedMeshTests::FPackedMeshEntity Subject = UE::PackedMeshTests::MakePackedMeshEntity(*World, PackedMesh);
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), Subject.MeshComponent);
				verse::mesh_component* MeshComponent = Subject.MeshComponent;
				FEntityAutomationAccess::NotifyInitialize(Subject.Entity, World);
				ENTITY_TEST_EQUAL(TEXT("Both batches have a render state"), 2, CountPrimitives(*MeshComponent));
				UE::SceneGraph::PackedMesh::ReleaseRetiredBatchRenderStates();
				ENTITY_TEST_EQUAL(TEXT("No retired state before the entity uninitializes"), 0, UE::SceneGraph::PackedMesh::GetNumRetiredBatchRenderStates());

				UE::SceneGraph::PackedMesh::SetBatchPSOPrecacheDispatchPending(*MeshComponent, true);
				UE::PackedMeshTests::Shutdown(Subject, *World);
				ENTITY_TEST_EQUAL(TEXT("Both batches are retired rather than freed under the deferred precache"), 2, UE::SceneGraph::PackedMesh::GetNumRetiredBatchRenderStates());
				UE::SceneGraph::PackedMesh::ReleaseRetiredBatchRenderStates();
				ENTITY_TEST_EQUAL(TEXT("They are kept while the precache is still deferred"), 2, UE::SceneGraph::PackedMesh::GetNumRetiredBatchRenderStates());

				// The per-frame release is what frees them in a game, so it is the one run here.
				UE::SceneGraph::PackedMesh::SetBatchPSOPrecacheDispatchPending(*MeshComponent, false);
				FTSTicker::GetCoreTicker().Tick(0.0f);
				ENTITY_TEST_EQUAL(TEXT("The next frame frees them once the precache ran"), 0, UE::SceneGraph::PackedMesh::GetNumRetiredBatchRenderStates());
			});

			It("LetsARetiredStateRunItsDeferredPSOPrecacheOnceItsImplementationIsFreed", [this]()
			{
				// A transaction that initializes and uninitializes the component retires its batches with the precache still
				// deferred to the commit, and a re-initialization that drops the implementation frees it before that commit.
				// The editor never defers the precache, so the pending mark is set by hand and the precache is run on request.
				UPackedMesh* PackedMesh = nullptr;
				verse::mesh_component* MeshComponent = MakePackedMeshEntity(1, 1, PackedMesh);
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), MeshComponent);
				FEntityAutomationAccess::NotifyInitialize(Entity, World);
				ENTITY_TEST_EQUAL(TEXT("Both batches have a render state"), 2, CountPrimitives(*MeshComponent));
				UE::SceneGraph::PackedMesh::ReleaseRetiredBatchRenderStates();
				ENTITY_TEST_EQUAL(TEXT("No retired state before the entity uninitializes"), 0, UE::SceneGraph::PackedMesh::GetNumRetiredBatchRenderStates());

				UE::SceneGraph::PackedMesh::SetBatchPSOPrecacheDispatchPending(*MeshComponent, true);
				ON_SCOPE_EXIT
				{
					UE::SceneGraph::PackedMesh::SetBatchPSOPrecacheDispatchPending(*MeshComponent, false);
					UE::SceneGraph::PackedMesh::ReleaseRetiredBatchRenderStates();
				};
				FEntityAutomationAccess::NotifyUninitialize(Entity, World);
				ENTITY_TEST_EQUAL(TEXT("Both batches are retired under the deferred precache"), 2, UE::SceneGraph::PackedMesh::GetNumRetiredBatchRenderStates());

				MeshComponent->SetWantsImplementation(false);
				FEntityAutomationAccess::NotifyInitialize(Entity, World);
				ENTITY_TEST_EQUAL(TEXT("The re-initialization dropped the implementation"), 0, CountPrimitives(*MeshComponent));

				ENTITY_TEST_EQUAL(TEXT("The deferred precache runs on both retired batches"), 2, UE::SceneGraph::PackedMesh::RunDeferredPSOPrecacheOnRetiredBatchRenderStates(*MeshComponent));
			});

			It("RetiresEvenABatchNothingElseCanReachInTheEditor", [this]()
			{
				// During the end of frame update the editor object cache queues the notifications a batch sends with its address,
				// and reads the batch when it drains them; a queued notification cannot be withdrawn, so a batch freed on the spot
				// could be read after it was freed. Never added to the scene, neither batch is held by the rendering thread.
				UPackedMesh* PackedMesh = BuildPackedMesh(World, 1, 1);
				ENTITY_TEST_NOT_NULL(TEXT("Packed mesh built"), PackedMesh);
				UE::PackedMeshTests::FPackedMeshEntity Subject = UE::PackedMeshTests::MakePackedMeshEntity(*World, PackedMesh);
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), Subject.MeshComponent);
				FEntityAutomationAccess::NotifyInitialize(Subject.Entity, World);
				ENTITY_TEST_EQUAL(TEXT("Both batches have a render state"), 2, CountPrimitives(*Subject.MeshComponent));
				UE::SceneGraph::PackedMesh::ReleaseRetiredBatchRenderStates();
				ENTITY_TEST_EQUAL(TEXT("No retired state before the entity uninitializes"), 0, UE::SceneGraph::PackedMesh::GetNumRetiredBatchRenderStates());

				UE::PackedMeshTests::Shutdown(Subject, *World);
				ENTITY_TEST_EQUAL(TEXT("Both batches are retired rather than freed on the spot"), 2, UE::SceneGraph::PackedMesh::GetNumRetiredBatchRenderStates());
				FTSTicker::GetCoreTicker().Tick(0.0f);
				ENTITY_TEST_EQUAL(TEXT("The next frame frees them"), 0, UE::SceneGraph::PackedMesh::GetNumRetiredBatchRenderStates());
			});

			It("TakesRetiredStatesOutOfTheObjectCache", [this]()
			{
				if (!UE::PackedMeshTests::CanInspectSceneProxies(*this))
				{
					return;
				}
				// The mesh rebuild fan-out walks this cache, and a retired state can outlive the implementation and the component it would call back into.
				auto CountCachedCubeInterfaces = [this]()
				{
					FObjectCacheContextScope ObjectCacheScope;
					int32 Count = 0;
					for (IStaticMeshComponent* Interface : ObjectCacheScope.GetContext().GetStaticMeshComponents(CubeMesh))
					{
						++Count;
					}
					return Count;
				};

				constexpr int32 NumEntities = 2;
				const int32 NumCachedBefore = CountCachedCubeInterfaces();
				UPackedMesh* PackedMesh = BuildPackedMesh(World, 1, 1);
				ENTITY_TEST_NOT_NULL(TEXT("Packed mesh built"), PackedMesh);
				TArray<UE::PackedMeshTests::FPackedMeshEntity> Subjects = AddPackedMeshEntitiesToScene(PackedMesh, NumEntities);
				ENTITY_TEST_EQUAL(TEXT("Every live cube batch is in the object cache"), NumCachedBefore + NumEntities, CountCachedCubeInterfaces());

				FRenderingThreadGate Gate;
				if (!Gate.IsHeld())
				{
					AddInfo(TEXT("No rendering thread: no batch is held by it."));
				}
				for (UE::PackedMeshTests::FPackedMeshEntity& Subject : Subjects)
				{
					UE::PackedMeshTests::Shutdown(Subject, *World);
				}
				if (Gate.IsHeld())
				{
					ENTITY_TEST_EQUAL(TEXT("Every batch is retired"), NumEntities * 2, UE::SceneGraph::PackedMesh::GetNumRetiredBatchRenderStates());
				}
				ENTITY_TEST_EQUAL(TEXT("No retired cube batch is left in the object cache"), NumCachedBefore, CountCachedCubeInterfaces());
			});

			It("DropsItsRefreshSubscriptionFromAPackedMeshMarkedAsGarbage", [this]()
			{
				UPackedMesh* PackedMesh = nullptr;
				MakePackedMeshEntity(1, 0, PackedMesh);
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh is built"), PackedMesh);
				AddToScene();
				ENTITY_TEST_TRUE(TEXT("The component listens to refreshes of its packed mesh"), PackedMesh->GetOnRefreshedDelegate().IsBound());

				// A packed mesh deleted or replaced in the editor is marked as garbage while the components drawing it still listen to it.
				FEntityAutomationAccess::NotifyRemovingFromScene(Entity, World);
				PackedMesh->MarkAsGarbage();
				FEntityAutomationAccess::NotifyUninitialize(Entity, World);
				const bool bStillBound = PackedMesh->GetOnRefreshedDelegate().IsBound();
				PackedMesh->ClearGarbage();
				ENTITY_TEST_FALSE(TEXT("Uninitializing drops the subscription even though the packed mesh is garbage"), bStillBound);
			});
		});

		Describe("ComponentRules", [this]()
		{
			It("CoexistsWithOtherComponentsAndRefusesASecondMeshComponent", [this]()
			{
				AddExpectedMessage(TEXT("already exist on this entity"), ELogVerbosity::Warning, EAutomationExpectedMessageFlags::Contains, 1);

				UPackedMesh* PackedMesh = nullptr;
				MakePackedMeshEntity(1, 0, PackedMesh);
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh is built"), PackedMesh);
				ENTITY_TEST_EQUAL(TEXT("Transform and mesh components coexist"), 2, FEntityAutomationAccess::GetNumEntityComponents(Entity));

				verse::mesh_component* SecondMeshComponent = NewObject<verse::mesh_component>(Entity, NAME_None, RF_Transient);
				TArray<TNotNull<verse::component*>, TInlineAllocator<1>> Components;
				Components.Add(SecondMeshComponent);
				ENTITY_TEST_FALSE(TEXT("Second mesh component refused"), Entity->AddComponentsNative(Components));
				ENTITY_TEST_EQUAL(TEXT("Component count unchanged"), 2, FEntityAutomationAccess::GetNumEntityComponents(Entity));
			});
		});

		Describe("CustomPrimitiveData", [this]()
		{
			It("DeliversAFlushedWriteToTheProxyOfEveryBatch", [this]()
			{
				if (!UE::PackedMeshTests::CanInspectSceneProxies(*this))
				{
					return;
				}
				UPackedMesh* PackedMesh = nullptr;
				verse::mesh_component* MeshComponent = MakePackedMeshEntity(1, 1, PackedMesh);
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), MeshComponent);
				AddToScene();
				UE::PackedMeshTests::TickWorld(*World, 1);
				FlushRenderingCommands();
				ENTITY_TEST_EQUAL(TEXT("Two batches"), 2, CountPrimitives(*MeshComponent));

				// Written once the proxies exist, so only the flush can bring the data to them.
				FCustomPrimitiveData* CustomPrimitiveData = MeshComponent->GetCustomPrimitiveDataForWrite();
				ENTITY_TEST_NOT_NULL(TEXT("The component exposes its custom primitive data"), CustomPrimitiveData);
				const TArray<float> Written = { 0.25f, 0.5f };
				CustomPrimitiveData->Data = Written;
				MeshComponent->FlushCustomPrimitiveDataToScene();

				// The scene applies a custom primitive data update the next time it updates its primitives, which a test world
				// that never renders a frame has to ask for.
				ENQUEUE_SCENE_UPDATE(PackedMeshTestsUpdateScenePrimitives, World->Scene)([Scene = World->Scene](FRHICommandListImmediate& RHICmdList)
				{
					Scene->UpdateAllPrimitiveSceneInfos(RHICmdList);
				});
				FlushRenderingCommands();

				const int32 NumUpdatedProxies = CountPrimitivesWhere(*MeshComponent, [&Written](const FPrimitiveSceneProxy& Proxy)
				{
					return Proxy.GetCustomPrimitiveData()->Data == Written;
				});
				ENTITY_TEST_EQUAL(TEXT("Every batch proxy carries the flushed data"), 2, NumUpdatedProxies);
			});
		});

		Describe("NaniteOverride", [this]()
		{
			It("UploadsPerInstanceCustomDataWhenTheNaniteOverrideIsItsOnlyReader", [this]()
			{
				if (!UE::PackedMeshTests::CanInspectSceneProxies(*this))
				{
					return;
				}
				IConsoleVariable* NaniteMaterialOverridesCVar = IConsoleManager::Get().FindConsoleVariable(TEXT("r.Nanite.MaterialOverrides"));
				if (!UseNanite(World->Scene->GetShaderPlatform()) || NaniteMaterialOverridesCVar == nullptr || NaniteMaterialOverridesCVar->GetInt() == 0)
				{
					AddInfo(TEXT("Skipped: a Nanite override only replaces the slot material where Nanite draws with r.Nanite.MaterialOverrides on; run with -dx12 to cover it."));
					return;
				}

				UMaterial* Override = MakePerInstanceCustomDataMaterial();
				ENTITY_TEST_NOT_NULL(TEXT("Override material created"), Override);
				// Flagged up front: PSO precaching runs its Nanite test before the scene add without setting usages, and that
				// test turns down a material not flagged for Nanite.
				Override->SetUsageByFlag(MATUSAGE_Nanite, true);
				ENTITY_TEST_TRUE(TEXT("The override reads per-instance custom data"), Override->GetCachedExpressionData().bHasPerInstanceCustomData);

				UMaterial* BaseMaterial = NewObject<UMaterial>(World, NAME_None, RF_Transient);
				BaseMaterial->SetUsageByFlag(MATUSAGE_InstancedStaticMeshes, true);
				BaseMaterial->NaniteOverrideMaterial.OverrideMaterialEditor = Override;
				ENTITY_TEST_FALSE(TEXT("The base material does not read per-instance custom data"), BaseMaterial->GetCachedExpressionData().bHasPerInstanceCustomData);
				ENTITY_TEST_TRUE(TEXT("The base material names the override for Nanite"), BaseMaterial->GetNaniteOverride() == Override);

				UStaticMesh* NaniteCube = DuplicateObject<UStaticMesh>(CubeMesh, World, TEXT("NaniteOverrideCube"));
				NaniteCube->SetFlags(RF_Transient);
				NaniteCube->GetNaniteSettings().bEnabled = true;
				UE::PackedMeshTests::ReassignSlotMaterial(NaniteCube, 0, BaseMaterial);
				ENTITY_TEST_TRUE(TEXT("The duplicate built Nanite data"), NaniteCube->HasValidNaniteData());
				ENTITY_TEST_TRUE(TEXT("The duplicate renders the base material"), NaniteCube->GetMaterial(0) == BaseMaterial);

				UPackedMesh* PackedMesh = nullptr;
				verse::mesh_component* MeshComponent = MakeSingleBatchEntity(NaniteCube, FSoftISMComponentDescriptor(), 1, PackedMesh);
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), MeshComponent);
				ENTITY_TEST_EQUAL(TEXT("One batch"), 1, PackedMesh->Batches.Num());
				ENTITY_TEST_EQUAL(TEXT("One custom data float per instance"), 1, PackedMesh->Batches[0].NumCustomDataFloats);

				// PSO precaching runs once the component is initialized, before it is ever added to the scene.
				FEntityAutomationAccess::NotifyInitialize(Entity, World);
				FMaterialInterfacePSOPrecacheParamsList Requests;
				UE::SceneGraph::PackedMesh::CollectBatchPSOPrecacheData(*MeshComponent, 0, Requests);
				FEntityAutomationAccess::NotifyAddedToScene(Entity, World);

				ENTITY_TEST_EQUAL(TEXT("One primitive"), 1, CountPrimitives(*MeshComponent));
				const FPrimitiveSceneProxy* Proxy = GetFirstSceneProxy(*MeshComponent);
				ENTITY_TEST_NOT_NULL(TEXT("Scene proxy created"), Proxy);
				ENTITY_TEST_TRUE(TEXT("The Nanite part is drawn by a Nanite proxy"), Proxy->IsNaniteMesh());
				const bool bShadesWithACustomDataReader = static_cast<const Nanite::FSceneProxy*>(Proxy)->GetMaterialSections().ContainsByPredicate([](const Nanite::FSceneProxyBase::FMaterialSection& Section) { return Section.bHasPerInstanceCustomData != 0; });
				ENTITY_TEST_TRUE(TEXT("The Nanite proxy shades the cube with the override, which reads per-instance custom data"), bShadesWithACustomDataReader);
				const FInstanceSceneDataBuffers* InstanceBuffers = Proxy->GetInstanceSceneDataBuffers();
				ENTITY_TEST_NOT_NULL(TEXT("Instance buffers uploaded"), InstanceBuffers);

				TArray<UMaterialInterface*> UsedMaterials;
				UE::PackedMeshTests::ForEachPrimitive(*MeshComponent, [&UsedMaterials](IPrimitiveComponent& Primitive)
				{
					Primitive.GetUsedMaterials(UsedMaterials);
				});

				// The proxy shades with the override, so the per-instance data, the used materials and the PSO requests all have to
				// follow it. Each reads the slot materials on its own path, so all three are reported rather than only the first.
				TestTrue(TEXT("The instance buffers carry the custom data the override reads"), InstanceBuffers->GetFlags().bHasPerInstanceCustomData != 0);
				TestTrue(TEXT("Used materials include the override the Nanite proxy shades with"), UsedMaterials.Contains(Override));
				TestTrue(TEXT("PSO precaching requests the override the Nanite proxy shades with"), Requests.ContainsByPredicate([Override](const FMaterialInterfacePSOPrecacheParams& Request) { return Request.MaterialInterface == Override; }));
			});
		});
	}
}

#endif // WITH_AUTOMATION_WORKER && WITH_EDITOR
