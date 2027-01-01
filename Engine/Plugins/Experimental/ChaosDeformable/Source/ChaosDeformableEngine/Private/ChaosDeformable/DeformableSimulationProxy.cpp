// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "ChaosDeformable/DeformableSimulationProxy.h"
#include "ChaosDeformable/DeformableAsset.h"
#include "ChaosDeformable/DeformableAssetPrivate.h"
#include "ChaosDeformable/DeformableCacheSchema.h"
#include "ChaosDeformable/DeformableComponentAdapter.h"
#include "ChaosClothAsset/ClothSimulationMesh.h"
#include "ChaosDeformableBase/DeformableSimulationModelBase.h"
#include "ChaosDeformableBase/CollisionSources.h"
#include "ChaosUnifiedDeformableSolver/ChaosDeformableFleshConstraints.h"
#include "ChaosUnifiedDeformableSolver/ChaosDeformableSimulationCollider.h"
#include "ChaosUnifiedDeformableSolver/ChaosDeformableSimulationFlesh.h"
#include "ChaosUnifiedDeformableSolver/ChaosDeformableSimulationCloth.h"
#include "ChaosUnifiedDeformableSolver/ChaosDeformableSimulationConfig.h"
#include "ChaosUnifiedDeformableSolver/ChaosUnifiedDeformableSolver.h"
#include "ChaosUnifiedDeformableSolver/ChaosUnifiedDeformableInputBuffer.h"
#include "Components/SkinnedMeshComponent.h"
#include "Engine/SkinnedAssetCommon.h"
#include "Engine/World.h"
#include "GeometryCollection/Facades/CollectionMuscleActivationFacade.h"
#include "PhysicsField/PhysicsFieldComponent.h"
#include "Rendering/SkeletalMeshRenderData.h"
#include "SceneInterface.h"
#include "ClothCollisionData.h"
#include "ClothingSimulation.h"
#include "Chaos/Deformable/ChaosDeformableSolverTypes.h"

DECLARE_CYCLE_STAT(TEXT("DeformableSimulationProxy Advance Solver Datas"), STAT_DeformableSimulationProxy_AdvanceSolverDatas, STATGROUP_ChaosDeformableAsset);
DECLARE_CYCLE_STAT(TEXT("DeformableSimulationProxy Write Simulation Data"), STAT_DeformableSimulationProxy_WriteSimulationData, STATGROUP_ChaosDeformableAsset);
DECLARE_CYCLE_STAT(TEXT("DeformableSimulationProxy Calculate Bounds"), STAT_DeformableSimulationProxy_CalculateBounds, STATGROUP_ChaosDeformableAsset);
DECLARE_CYCLE_STAT(TEXT("Deformable Total"), STAT_DeformableTotalTime, STATGROUP_ChaosDeformableAsset);
DECLARE_CYCLE_STAT(TEXT("Deformable Writeback"), STAT_DeformableWriteback, STATGROUP_ChaosDeformableAsset);

CSV_DECLARE_CATEGORY_MODULE_EXTERN(ENGINE_API, Animation);

namespace UE::Chaos::Deformable
{
#if !defined(CHAOS_TRANSFORM_CLOTH_SIMUL_DATA_ISPC_ENABLED_DEFAULT)
#define CHAOS_TRANSFORM_CLOTH_SIMUL_DATA_ISPC_ENABLED_DEFAULT 1
#endif

	// Support run-time toggling on supported platforms in non-shipping configurations
#if INTEL_ISPC && !UE_BUILD_SHIPPING
	static bool bTransformDeformableSimulData_ISPC_Enabled = CHAOS_TRANSFORM_CLOTH_SIMUL_DATA_ISPC_ENABLED_DEFAULT;
	static FAutoConsoleVariableRef CVarTransformClothSimukDataISPCEnabled(TEXT("p.ChaosDeformableAsset.TransformClothSimulData.ISPC"), bTransformDeformableSimulData_ISPC_Enabled, TEXT("Whether to use ISPC optimizations when transforming simulation data back to reference bone space."));
#else
	static constexpr bool bTransformDeformableSimulData_ISPC_Enabled = INTEL_ISPC && CHAOS_TRANSFORM_CLOTH_SIMUL_DATA_ISPC_ENABLED_DEFAULT;
#endif

	float DeltaTimeDecay = 0.03f;
	FAutoConsoleVariableRef CVarDeltaTimeDecay(TEXT("p.ChaosDeformableAsset.DeltaTimeDecay"), DeltaTimeDecay, TEXT("Delta Time smoothing decay (1 = no smoothing)"));

	bool bEnableAsyncClothInitialization = false;
	FAutoConsoleVariableRef CVarEnableAsyncClothInitialization(TEXT("p.ChaosDeformableAsset.EnableAsyncClothInitialization"), bEnableAsyncClothInitialization, TEXT("Enable asynchronous deformable proxy initialization"));

	bool bWaitForAsyncClothInitialization = true;
	FAutoConsoleVariableRef CVarWaitForAsyncClothInitialization(TEXT("p.ChaosDeformableAsset.WaitForAsyncClothInitialization"), bWaitForAsyncClothInitialization, TEXT("When asynchronous deformable proxy initialization is enabled, wait for initialization to complete to start up the simulation. Otherwise, the simulation is disabled until initialization has completed."));

	bool bSimulationDataCheckFinite = true;
	FAutoConsoleVariableRef CVarSimulationDataCheckFinite(TEXT("p.ChaosDeformableAsset.SimulationDataCheckFinite"), bSimulationDataCheckFinite, TEXT("Check for nans/infs in deformable simulation data"));
	bool bSimulationDataResetOnNonFinite = true;
	FAutoConsoleVariableRef CVarSimulationDataResetOnNonFinite(TEXT("p.ChaosDeformableAsset.SimulationDataResetOnNonFinite"), bSimulationDataResetOnNonFinite, TEXT("Reset deformable simulation if a nan/inf is detected. Requires p.ChaosDeformableAsset.SimulationDataCheckFinite"));

	static FAutoConsoleTaskPriority CPrio_DeformableSimulationProxyParallelTask(
		TEXT("TaskGraph.TaskPriorities.DeformableSimulationProxyParallelTask"),
		TEXT("Task and thread priority for the deformable simulation proxy."),
		ENamedThreads::HighThreadPriority, // If we have high priority task threads, then use them...
		ENamedThreads::NormalTaskPriority, // .. at normal task priority
		ENamedThreads::HighTaskPriority);  // If we don't have high priority threads, then use normal priority threads at high task priority instead

	class FDeformableSimulationProxyParallelTask : public FDeformableSimulationProxyParallelTaskBase
	{
	public:
		using FDeformableSimulationProxyParallelTaskBase::FDeformableSimulationProxyParallelTaskBase;

		static ENamedThreads::Type GetDesiredThread()
		{
			static IConsoleVariable* const CVarClothPhysicsUseTaskThread = IConsoleManager::Get().FindConsoleVariable(TEXT("p.ClothPhysics.UseTaskThread"));

			if (CVarClothPhysicsUseTaskThread && CVarClothPhysicsUseTaskThread->GetBool())
			{
				return CPrio_DeformableSimulationProxyParallelTask.Get();
			}
			return ENamedThreads::GameThread;
		}
	};

	// Simulation mesh for cloth and flesh pieces, reading its frame inputs from the proxy input buffer
	class FDeformableSimulationMesh final : public ::UE::Chaos::ClothAsset::FClothSimulationMesh
	{
	public:
		FDeformableSimulationMesh(
			const FChaosDeformableSimulationModelBase& InDeformableSimulationModel,
			const FDeformableSimulationProxy& InDeformableSimulationProxy,
			const TArray<TSharedRef<const FManagedArrayCollection>>& InManagedArrayCollections,
			const FString& DebugName)
			: FClothSimulationMesh(InDeformableSimulationModel, InManagedArrayCollections, DebugName)
			, DeformableSimulationProxy(InDeformableSimulationProxy)
		{
		}

		virtual int32 GetLODIndex() const override
		{
			const TSharedPtr<const ::Chaos::Softs::FUnifiedDeformableInputBuffer>& Buffer = DeformableSimulationProxy.GetInputBuffer();
			const int32 RequestedLOD = Buffer.IsValid() ? Buffer->LodIndex : (GetNumLODs() - 1);
			// Not clamped: a piece with fewer LODs than the merged asset has no render sections above its last LOD, so it stops simulating there
			return IsValidLODIndex(RequestedLOD) ? RequestedLOD : INDEX_NONE;
		}

		virtual const TArray<FTransform>& GetBoneTransforms() const override
		{
			static const TArray<FTransform> EmptyBoneTransforms;
			const TSharedPtr<const ::Chaos::Softs::FUnifiedDeformableInputBuffer>& Buffer = DeformableSimulationProxy.GetInputBuffer();
			return Buffer.IsValid() ? Buffer->BoneTransforms : EmptyBoneTransforms;
		}

		virtual const FTransform& GetComponentToWorldTransform() const override
		{
			const TSharedPtr<const ::Chaos::Softs::FUnifiedDeformableInputBuffer>& Buffer = DeformableSimulationProxy.GetInputBuffer();
			return Buffer.IsValid() ? Buffer->ComponentTransform : FTransform::Identity;
		}

		virtual const TArray<FMatrix44f>& GetRefToLocalMatrices() const override
		{
			static const TArray<FMatrix44f> EmptyRefToLocal;
			const TSharedPtr<const ::Chaos::Softs::FUnifiedDeformableInputBuffer>& Buffer = DeformableSimulationProxy.GetInputBuffer();
			return Buffer.IsValid() ? Buffer->RefToLocalMatrices : EmptyRefToLocal;
		}

	private:
		const FDeformableSimulationProxy& DeformableSimulationProxy;
	};

	void FDeformableSimulationProxy::ExecuteParallelTask(EDeformableSimulationProxyTaskType Type)
	{
		FScopeCycleCounterUObject ContextScope(ComponentAdapter.GetOwnerComponent().GetSkinnedAsset());
		SCOPE_CYCLE_COUNTER(STAT_DeformableTotalTime);
		CSV_SCOPED_TIMING_STAT(Animation, Deformable);
		if (Type == EDeformableSimulationProxyTaskType::Initialization)
		{
			ExecuteInitialization();
		}
		else
		{
			// The physics step reads its delta time from the latest input buffer stashed by the producer thread
			AdvanceSolverDatas(0.f);
		}
	}

	FDeformableSimulationProxy::FDeformableSimulationProxy(const IDeformableComponentAdapter& InComponentAdapter)
		: ComponentAdapter(InComponentAdapter)
		, CollisionSourcesProxy(MakeUnique<UE::Chaos::Deformable::FCollisionSourcesProxy>(InComponentAdapter.GetCollisionSources()))
		, Solver(nullptr)
	{
	}

	FDeformableSimulationProxy::~FDeformableSimulationProxy()
	{
		WaitForParallelInitialization_GameThread();
		WaitForParallelSimulationTask_GameThread();  // No writeback, the host may already be tearing down
	}

	void FDeformableSimulationProxy::PostConstructor()
	{
		PostConstructorInternal(bEnableAsyncClothInitialization);
	}

	void FDeformableSimulationProxy::HardResetSimulation_GameThread()
	{
		check(IsInGameThread());
		WaitForParallelInitialization_GameThread();
		WaitForParallelSimulationTask_GameThread();  // The simulation objects are about to be rebuilt, so the pending results are discarded
		SimulationTime = 0.f;  // The rebuilt deformables start in bind pose, a zero time triggers the first-frame reset to the start pose
		constexpr bool bAsyncInitialization = false;
		PostConstructorInternal(bAsyncInitialization);
	}

	void FDeformableSimulationProxy::SetCacheFrame_GameThread(FDeformableCacheFrame&& CacheFrame)
	{
		check(IsInGameThread());
		CompleteParallelSimulation_GameThread();  // The solver can't be written while a step is in flight
		ApplyCacheFrame(CacheFrame);
	}

	void FDeformableSimulationProxy::ApplyCacheParticleActivations(TConstArrayView<float> ParticleActivations)
	{
		using namespace ::Chaos;
		if (!Solver || ParticleActivations.IsEmpty())
		{
			return;
		}
		TArray<FDeformableCacheParticleRange> ParticleRanges;
		TArray<int32> RangeIds;
		FDeformableCacheSchema::GetParticleRanges(*Solver, ParticleRanges, RangeIds);
		for (int32 RangeIndex = 0; RangeIndex < ParticleRanges.Num(); ++RangeIndex)
		{
			const FDeformableCacheParticleRange& ParticleRange = ParticleRanges[RangeIndex];
			if (FDeformableFleshConstraints* const Flesh = Solver->GetSoftBodyTypedDeformableConstraints<FDeformableFleshConstraints>(RangeIds[RangeIndex]))
			{
				if (ParticleRange.Offset + ParticleRange.Num <= ParticleActivations.Num())
				{
					Flesh->SetParticleActivation(ParticleActivations.Slice(ParticleRange.Offset, ParticleRange.Num));
				}
			}
		}
	}

	void FDeformableSimulationProxy::ApplyCacheFrame(FDeformableCacheFrame& CacheFrame)
	{
		using namespace ::Chaos;
		if (!Solver || CacheFrame.CachedPositions.IsEmpty())  // An empty frame would otherwise disable the soft bodies with nothing to show
		{
			return;
		}

		// The sim step is skipped while a cache is shown, so refresh the reference space transforms here
		Solver->RefreshReferenceSpaceTransforms();

		// The cached global particle ranges, in the order the cache schema records the deformables
		TArray<FDeformableCacheParticleRange> ParticleRanges;
		TArray<int32> RangeIds;
		FDeformableCacheSchema::GetParticleRanges(*Solver, ParticleRanges, RangeIds);

		// Only the positions are written, the velocities are seeded when a recording restarts from the cache, so they aren't rebased
		CacheFrame.CachedVelocities.Reset();
		RebaseCacheFrame(CacheFrame, ParticleRanges,
			[this](int32 GroupId) { return FDeformableCacheSchema::FindReferenceTransform(*Solver, GroupId); });

		const int32 NumCachedParticles = FMath::Min(CacheFrame.CacheIndices.Num(), CacheFrame.CachedPositions.Num());  // Guard against a corrupt cache
		for (int32 CacheIndex = 0; CacheIndex < NumCachedParticles; ++CacheIndex)
		{
			const int32 GlobalIndex = CacheFrame.CacheIndices[CacheIndex];
			const int32 RangeIndex = FindCacheParticleRange(ParticleRanges, GlobalIndex);
			if (RangeIndex != INDEX_NONE)
			{
				Solver->GetParticleXsView(RangeIds[RangeIndex])[GlobalIndex - ParticleRanges[RangeIndex].Offset] = Softs::FSolverVec3(CacheFrame.CachedPositions[CacheIndex]);
			}
		}

		// Deactivate the soft bodies so the evolution skips them, otherwise the kinematic update re-drives them from the live animation
		for (const int32 RangeId : RangeIds)
		{
			Solver->EnableParticles(RangeId, false);
		}
	}

	void FDeformableSimulationProxy::PostConstructorInternal(bool bAsyncInitialization)
	{
		BeginInitialization_GameThread();
		if (bAsyncInitialization)
		{
			ParallelInitializationTask = TGraphTask<FDeformableSimulationProxyParallelTask>::CreateTask(nullptr, ENamedThreads::GameThread).ConstructAndDispatchWhenReady(*this, EDeformableSimulationProxyTaskType::Initialization);
			// Note: Complete Initialization will be handled when the parallel task completes.
		}
		else
		{
			ExecuteInitialization();
			CompleteInitialization_GameThread();
		}
	}

	void FDeformableSimulationProxy::BeginInitialization_GameThread()
	{
		LLM_SCOPE_BYNAME(TEXT("Physics/Cloth"));
		using namespace ::Chaos;

		check(IsInGameThread());

		// Reset all simulation arrays
		Configs.Reset();
		Meshes.Reset();
		Colliders.Reset();
		Deformables.Reset();
		DeformablesAssetGuid.Reset();
		DeformablesAssetIndex.Reset();
		DeformableIndexByModel.Reset();
		DeformableSimulationModels.Reset();

		// Create solver config simulation thread object first, the solver is constructed from it
		const int32 SolverConfigIndex = Configs.Emplace(MakeUnique<FDeformableSimulationConfig>(ComponentAdapter.GetSolverPropertyCollections()));

		Solver = MakeUnique<::Chaos::Softs::FUnifiedDeformableSolver>(Configs[SolverConfigIndex].Get());

		// Setup startup transforms (read directly from the owner component; the first input buffer is
		// pushed later from the host's per-frame preparation).
		constexpr bool bNeedsReset = true;
		const USkinnedMeshComponent& OwnerComponent = ComponentAdapter.GetOwnerComponent();
		const FTransform ComponentTransform = OwnerComponent.GetComponentTransform();
		const FReal LocalSpaceScale = 1. / FMath::Max((FReal)ComponentAdapter.GetGeometryScale(), UE_SMALL_NUMBER);
		Solver->SetLocalSpaceScale(LocalSpaceScale, bNeedsReset);
		Solver->SetLocalSpaceLocation((FVec3)ComponentTransform.GetLocation(), bNeedsReset);
		Solver->SetLocalSpaceRotation((FQuat)ComponentTransform.GetRotation());

		// Create mesh simulation thread objects
		const FReferenceSkeleton* const ReferenceSkeleton = ComponentAdapter.GetReferenceSkeleton();

		FString DebugName;
#if !UE_BUILD_SHIPPING
		DebugName = OwnerComponent.GetOwner() ?
			FString::Format(TEXT("{0}|{1}"), { OwnerComponent.GetOwner()->GetActorNameOrLabel(), OwnerComponent.GetName() }) :
			OwnerComponent.GetName();
#endif

		int32 ValidAssetIndex = -1;
		for (const UDeformableAsset* const Asset : ComponentAdapter.GetAssets())
		{
			if (!Asset)
			{
				continue;
			}
			++ValidAssetIndex;
			for (int32 ModelIndex = 0; ModelIndex < Asset->GetNumSimulationModels(); ++ModelIndex)
			{
				if (ComponentAdapter.GetSimulationGroupId(Asset, ModelIndex) == INDEX_NONE)
				{
					continue;  // Model isn't bound to any render section
				}
				const TSharedPtr<const FChaosDeformableSimulationModelBase> DeformableSimulationModel = ComponentAdapter.GetActiveDeformableSimulationModel(Asset, ModelIndex);
				if (!DeformableSimulationModel)
				{
					continue;
				}

				DeformableSimulationModels.Add(DeformableSimulationModel);
				const int32 MeshIndex = Meshes.Emplace(MakeUnique<FDeformableSimulationMesh>(*DeformableSimulationModel, *this, Asset->GetCollections(ModelIndex), DebugName));

				// Create collider simulation thread object
				const int32 ColliderIndex = Colliders.Emplace(MakeUnique<FDeformableSimulationCollider>(Asset->GetPhysicsAssetForModel(ModelIndex), ReferenceSkeleton));
				Colliders[ColliderIndex]->SetCollisionData(&CollisionSourcesProxy->GetCollisionData());

				// Create deformable config simulation thread object (per model - used for both cloth and flesh)
				const int32 ModelConfigIndex = Configs.Emplace(MakeUnique<FDeformableSimulationConfig>(ComponentAdapter.GetPropertyCollections(Asset, ModelIndex)));

				// The solver keys per-deformable state by group id, so each deformable gets a unique one; the render sections are keyed by the simulation groups built below
				const int32 GroupId = Deformables.Num();
				int32 DeformableIndex = INDEX_NONE;
				if (Asset->GetAssetType(ModelIndex) == EChaosDeformablePieceAssetType::Cloth)
				{
					// Create cloth simulation thread object
					DeformableIndex = Deformables.Emplace(MakeUnique<FDeformableSimulationCloth>(
						Configs[ModelConfigIndex].Get(),
						Meshes[MeshIndex].Get(),
						ColliderIndex != INDEX_NONE ? TArray<FDeformableSimulationCollider*>({ Colliders[ColliderIndex].Get() }) : TArray<FDeformableSimulationCollider*>(),
						GroupId));
				}
				else if (Asset->GetAssetType(ModelIndex) == EChaosDeformablePieceAssetType::Flesh)
				{
					// Create flesh simulation thread object
					DeformableIndex = Deformables.Emplace(MakeUnique<FDeformableSimulationFlesh>(
						Configs[ModelConfigIndex].Get(),
						Meshes[MeshIndex].Get(),
						ColliderIndex != INDEX_NONE ? TArray<FDeformableSimulationCollider*>({ Colliders[ColliderIndex].Get() }) : TArray<FDeformableSimulationCollider*>(),
						GroupId));
				}
				if (Deformables.IsValidIndex(DeformableIndex))
				{
					DeformablesAssetGuid.Add(Asset->GetAssetGuid(ModelIndex));
					DeformablesAssetIndex.Add(ValidAssetIndex);
					DeformableIndexByModel.Add(TPair<const UDeformableAsset*, int32>(Asset, ModelIndex), DeformableIndex);
				}
			}
		}

		// Resolve each gathered group's asset models into deformable indices, keeping the bind order
		TArray<IDeformableComponentAdapter::FSimulationGroupDescriptor> Descriptors;
		ComponentAdapter.GatherSimulationGroups(Descriptors);
		SimulationGroups = BuildSimulationGroups<UDeformableAsset>(Descriptors, DeformableIndexByModel);

		// Seed an identity bind-pose buffer so the mesh's buffer-backed accessors return valid data during the parallel-task AddDeformable -> Update.
		SetInputBuffer(FillInputBuffer(0.f, /*bIsInitialization=*/true));
	}

	void FDeformableSimulationProxy::ExecuteInitialization()
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(DeformableSimulationProxy_ExecuteInitialization);
		LLM_SCOPE_BYNAME(TEXT("Physics/Cloth"));
		const FSolverRunningScope SolverRunningScope(*this);
		int32 LocalNumDeformables = 0;
		int32 LocalNumKinematicParticles = 0;
		int32 LocalNumDynamicParticles = 0;
		const TArray<const UDeformableAsset*> Assets = ComponentAdapter.GetAssets();
		const UDeformableAsset* const SolverConfigAsset = ComponentAdapter.GetSolverConfigAsset();
		check(Deformables.Num() == DeformablesAssetGuid.Num());
		if (SolverConfigAsset)
		{
			// The solver-config asset's LOD-invariant collection feeds the solver-level property reads (shared-solver convention)
			Solver->SetLODInvariantCollection(SolverConfigAsset->GetLODInvariantCollection());
			for (const TUniquePtr<::Chaos::FDeformableSimulationBase>& Deformable : Deformables)
			{
				Solver->AddDeformable(Deformable.Get()); // Initialize particles and individual constraints
				Deformable->RequestReset();
				++LocalNumDeformables;
				LocalNumKinematicParticles += Deformable->GetNumActiveKinematicParticles();
				LocalNumDynamicParticles += Deformable->GetNumActiveDynamicParticles();
			}
		}

		// Update deformable stats
		NumDeformables = LocalNumDeformables;
		NumKinematicParticles = LocalNumKinematicParticles;
		NumDynamicParticles = LocalNumDynamicParticles;

		// Add the cross-asset constraints spanning the pieces of the asset.
		// Constraint sets resolve against their own asset's pieces: piece guids are only unique within one asset
		// (two deformable assets built from the same source piece share its guid).
		if (SolverConfigAsset && Deformables.Num())
		{
			TArray<::Chaos::Softs::FDeformableCrossAssetSource> CrossAssetSources;
			CrossAssetSources.Reserve(Assets.Num());
			for (const UDeformableAsset* const Asset : Assets)
			{
				if (Asset)
				{
					::Chaos::Softs::FDeformableCrossAssetSource& Source = CrossAssetSources.AddDefaulted_GetRef();
					Source.SpringCollections.Add(Asset->GetDeformableCollections());
					// The springs imported from the input assets (e.g. outfit cross-piece springs) resolve against the same pieces
					const TConstArrayView<TSharedRef<const FManagedArrayCollection>> CrossPieceCollections = Asset->GetCrossPieceCollections();
					if (!CrossPieceCollections.IsEmpty())
					{
						Source.SpringCollections.Emplace(CrossPieceCollections);
					}
				}
			}
			check(Deformables.Num() == DeformablesAssetIndex.Num());
			for (int32 DeformableIndex = 0; DeformableIndex < Deformables.Num(); ++DeformableIndex)
			{
				CrossAssetSources[DeformablesAssetIndex[DeformableIndex]].Pieces.Add(DeformablesAssetGuid[DeformableIndex], Deformables[DeformableIndex].Get());
			}
			Solver->InitializeCrossAssetConstraints(SolverConfigAsset->GetLODInvariantCollection(), MoveTemp(CrossAssetSources));
		}
	}

	void FDeformableSimulationProxy::CompleteInitialization_GameThread()
	{
		check(IsInGameThread());
		using namespace ::Chaos;

		WaitForParallelInitialization_GameThread();

		// Set start pose: advance the solver without stepping, using the bind-pose input buffer seeded in BeginInitialization_GameThread.
		constexpr Softs::FSolverReal NoAdvanceDt = 0.f;
		::Chaos::Softs::FUnifiedDeformableSolver::FPhysicsThreadAccess PhysicsThreadSolver = PhysicsThreadAccess();

		PhysicsThreadSolver.Update(NoAdvanceDt);
		bIsInitialized = true;
	}

	void FDeformableSimulationProxy::AdvanceSolverDatas(const float /*DeltaTime*/)
	{
		using namespace ::Chaos;

		// Arg ignored; the producer (game thread or caching worker) set the frame's input buffer before the step
		const FSolverRunningScope SolverRunningScope(*this);
		const TSharedPtr<const ::Chaos::Softs::FUnifiedDeformableInputBuffer> Buffer = InputBuffer;
		if (!Buffer.IsValid())
		{
			return;
		}

		// Defensive gate: dataflow path doesn't pre-gate, must check here.
		if (!IsSimulating(Buffer->DeltaTime))
		{
			return;
		}

		TRACE_CPUPROFILER_EVENT_SCOPE(FDeformableSimulationProxy_AdvanceSolverDatas);
		SCOPE_CYCLE_COUNTER(STAT_DeformableSimulationProxy_AdvanceSolverDatas);

		const double StartTime = FPlatformTime::Seconds();
		const float PrevSimulationTime = SimulationTime;

		const Softs::FSolverReal DeltaTime = (Softs::FSolverReal)Buffer->DeltaTime;
		const bool bAllowTimeStepSmoothing = !Buffer->bFixedTimeStep;
		const Softs::FSolverReal SmoothedDeltaTime = GetSmoothedDeltaTime(DeltaTime, Solver->GetDeltaTime(), DeltaTimeDecay, bAllowTimeStepSmoothing);

		const bool bNeedsReset = (bNeedResetClothFromNanCheck || Buffer->bReset || PrevSimulationTime == 0.f);  // Reset on the first frame too since the simulation is created in bind pose, and not in start pose
		const bool bNeedsTeleport = Buffer->bIsTeleported;
		bIsTeleported = bNeedsTeleport;

		// Update Solver animatable parameters
		// Follow the buffer's LOD so per-LOD solver properties track switches; INDEX_NONE keeps the last valid LOD
		if (Buffer->LodIndex != INDEX_NONE)
		{
			Solver->SetSolverLOD(Buffer->LodIndex);
		}
		Solver->SetLocalSpaceLocation((FVec3)Buffer->ComponentTransform.GetLocation(), bNeedsReset);
		Solver->SetLocalSpaceRotation((FQuat)Buffer->ComponentTransform.GetRotation());
		Solver->SetVelocityScale(CalculateSolverVelocityScale(Buffer->VelocityScale, SmoothedDeltaTime, DeltaTime, bNeedsReset));
		Solver->SetWindVelocity(Softs::FSolverVec3(Buffer->WindVelocity));
		Solver->SetGravity(Softs::FSolverVec3(Buffer->WorldGravity));
		Solver->EnableClothGravityOverride(true);

		// Per-deformable reset/teleport/morph requests
		for (const TUniquePtr<FDeformableSimulationBase>& Deformable : Deformables)
		{
			if (bNeedsReset)
			{
				Deformable->RequestReset();
			}
			if (bNeedsTeleport)
			{
				Deformable->RequestTeleport();
			}
			if (Buffer->bResetRestLengthsWithMorphTarget)
			{
				Deformable->RequestRestLengthReset(Buffer->ResetRestLengthsMorphTargetName);
			}
		}
		bNeedResetClothFromNanCheck = false;

		// Hand the snapshot buffer to each soft body for type-specific intake via PushFrameInputs.
		for (const TUniquePtr<FDeformableSimulationBase>& Deformable : Deformables)
		{
			Deformable->PushFrameInputs(*Buffer);
		}

		{
			Softs::FUnifiedDeformableSolver::FPhysicsThreadAccess PhysicsThreadSolver = PhysicsThreadAccess();
			PhysicsThreadSolver.Simulate(SmoothedDeltaTime);

			// Keep the actual used number of iterations for the stats
			if (const Softs::FDeformableEvolution* Evolution = PhysicsThreadSolver.GetEvolution())
			{
				NumIterations = Evolution->GetNumUsedIterations();
			}
			NumSubsteps = Solver->GetNumSubsteps();
		}

		UpdateSimulationTime(StartTime, PrevSimulationTime);

		// Update particle counts (may change with LOD switching)
		NumKinematicParticles = 0;
		NumDynamicParticles = 0;
		for (const TUniquePtr<FDeformableSimulationBase>& Deformable : Deformables)
		{
			NumKinematicParticles += Deformable->GetNumActiveKinematicParticles();
			NumDynamicParticles += Deformable->GetNumActiveDynamicParticles();
		}

		// Published as atomics so that readers don't walk the collider state this thread mutates
		FClothCollisionCounts ColliderCounts;
		for (const TUniquePtr<FDeformableSimulationCollider>& Collider : Colliders)
		{
			Collider->AccumulateCollisionCounts(Solver.Get(), ColliderCounts);
		}
		SetColliderCounts(ColliderCounts);
	}

	void FDeformableSimulationProxy::StartParallelSimulation_GameThread()
	{
		check(IsInGameThread());
		ParallelTask.SafeRelease();
		ParallelTask = TGraphTask<FDeformableSimulationProxyParallelTask>::CreateTask(nullptr, ENamedThreads::GameThread).ConstructAndDispatchWhenReady(*this);
	}

	void FDeformableSimulationProxy::OnParallelSimulationCompleted_GameThread()
	{
		ReadFromSimulation_GameThread(0.f);
	}

	void FDeformableSimulationProxy::UpdateDeformableLODs()
	{
		using namespace ::Chaos;
		check(!IsValidRef(ParallelInitializationTask));
		// The dt = 0 rebind below mutates solver state, so the solver must not be running
		check(!bIsSolverRunning);

		// Cache playback keeps soft bodies deactivated; a LOD rebind here would re-activate them against the cached data
		if (!GameThreadAccess().GetEnableSolver())
		{
			return;
		}

		bool bAnyLODsChanged = false;
		for (const TUniquePtr<FDeformableSimulationBase>& Deformable : Deformables)
		{
			if (!Deformable->GetMesh())
			{
				continue;  // Invalid or empty deformable
			}

			// If the LOD has changed while the simulation is suspended, the deformable still needs to be updated with the correct LOD data
			const int32 LODIndex = Deformable->GetMesh()->GetLODIndex();
			if (LODIndex != Deformable->GetLODIndex())
			{
				bAnyLODsChanged = true;
			}
		}
		if (bAnyLODsChanged)
		{
			// Suspended rebind must also pick up the per-LOD solver properties
			Solver->SetSolverLOD(ComponentAdapter.GetOwnerComponent().GetPredictedLODLevel());
			// dt = 0, LOD re-bind only (skip Update's time-step branch); suspended sim must not step.
			::Chaos::Softs::FUnifiedDeformableSolver::FPhysicsThreadAccess PhysicsThreadSolver = PhysicsThreadAccess();
			PhysicsThreadSolver.Update(Softs::FSolverReal(0.));
		}
	}

	void FDeformableSimulationProxy::WriteSimulationData()
	{
		using namespace ::Chaos;

		CSV_SCOPED_TIMING_STAT(Animation, Deformable);
		TRACE_CPUPROFILER_EVENT_SCOPE(FDeformableSimulationProxy_WriteSimulationData);
		SCOPE_CYCLE_COUNTER(STAT_DeformableSimulationProxy_WriteSimulationData);
		SCOPE_CYCLE_COUNTER(STAT_DeformableWriteback)

		if (!Deformables.Num())
		{
			CurrentSimulationData.Reset();
			return;
		}

		// Drop the entries of groups that no longer exist, e.g. after the deformables were rebuilt
		for (TMap<int32, FClothSimulData>::TIterator It = CurrentSimulationData.CreateIterator(); It; ++It)
		{
			const int32 SimulationGroupId = It.Key();
			if (!SimulationGroups.ContainsByPredicate([SimulationGroupId](const FSimulationGroup& SimulationGroup) { return SimulationGroup.SimulationGroupId == SimulationGroupId; }))
			{
				It.RemoveCurrent();
			}
		}

		const USkinnedMeshComponent& OwnerComponent = ComponentAdapter.GetOwnerComponent();
		const TSharedPtr<const ::Chaos::Softs::FUnifiedDeformableInputBuffer>& Buffer = GetInputBuffer();

		FSimulationGroupsWriteContext Context;
		Context.OwnerComponent = &OwnerComponent;
		Context.ComponentTransform = Buffer.IsValid() ? Buffer->ComponentTransform : OwnerComponent.GetComponentTransform();
		Context.LocalSpaceLocation = Solver->GetLocalSpaceLocation();  // Note: Since the ReferenceSpaceTransform can be suspended with the simulation, it is important that the suspended local space location is used too in order to get the simulation data back into reference space
		Context.LocalSpaceScale = Solver->GetLocalSpaceScale();
		Context.TargetLODIndex = INDEX_NONE;  // The owner component LOD index can be different to the deformable mesh LOD index, each deformable reports its own
		Context.bCheckFinite = bSimulationDataCheckFinite;
		Context.bUseISPC = bTransformDeformableSimulData_ISPC_Enabled;

		auto GetDeformableOutput = [this](int32 DeformableIndex, FSimulationPieceOutput& OutPieceOutput)
			{
				const FDeformableSimulationBase* const Deformable = Deformables.IsValidIndex(DeformableIndex) ? Deformables[DeformableIndex].Get() : nullptr;
				const FSimulationMeshBase* const Mesh = Deformable ? Deformable->GetMesh() : nullptr;
				if (!Mesh || Deformable->GetLODIndex() == INDEX_NONE)
				{
					OutPieceOutput.NumVertices = 1;  // Counted as a non simulated contributor, an invalid or empty deformable keeps its whole group skinned
					return;
				}

				// If the LOD has changed while the simulation is suspended, the deformable still needs to be updated with the correct LOD data
				// This should be handled by calling UpdateDeformableLODs when not ticking/simulating.
				// Holds on both paths: simulating frames read the same buffer, suspended frames rebind via UpdateDeformableLODs first
				const int32 LODIndex = Mesh->GetLODIndex();
				ensure(LODIndex == Deformable->GetLODIndex());

				OutPieceOutput.Positions = Deformable->GetParticlePositions();
				OutPieceOutput.Normals = Deformable->GetParticleNormals();
				OutPieceOutput.NumVertices = FMath::Max(OutPieceOutput.Positions.Num(), 1);
				OutPieceOutput.bIsSimulated = Deformable->GetParticleRangeId() != INDEX_NONE;
				OutPieceOutput.ReferenceBoneIndex = Deformable->GetReferenceBoneIndex();
				OutPieceOutput.ReferenceSpaceTransform = Deformable->GetReferenceSpaceTransform();  // Can lag the current bone transform while the simulation is suspended
				OutPieceOutput.OwnerLODIndex = Mesh->GetOwnerLODIndex(LODIndex);
			};

		const FSimulationGroupsWriteResult Result = WriteSimulationGroups(SimulationGroups, GetDeformableOutput, Context, CurrentSimulationData);
		if (Result.bHasInvalidReferenceBoneTransforms)
		{
			UE_CLOGF(!bHasInvalidReferenceBoneTransforms, LogChaosDeformableAsset, Warning, "Failed to write back deformable simulation data for component %ls as bone transforms are invalid.", *OwnerComponent.GetName());
			bHasInvalidReferenceBoneTransforms = true;
		}
		if (Result.bHasNonFiniteData)
		{
			UE_LOGF(LogChaosDeformableAsset, Warning, "Failed to write back deformable simulation data for component %ls as simulation contains non-finite values.", *OwnerComponent.GetName());
			ensure(false);
			if (bSimulationDataResetOnNonFinite)
			{
				bNeedResetClothFromNanCheck = true;
			}
		}
	}

	FBoxSphereBounds FDeformableSimulationProxy::CalculateBounds_AnyThread() const
	{
		SCOPE_CYCLE_COUNTER(STAT_DeformableSimulationProxy_CalculateBounds);

		// Can't wait here (EOF parallel-for): skip while a task is queued or running, or the Dataflow editor steps the solver synchronously
		if (Solver && bIsInitialized && IsParallelTaskIdle() && !bIsSolverRunning)  // The async initialization task builds the solver until bIsInitialized
		{
			// World-space bounds from the solver, shifted into component-relative space.
			// TODO: doesn't account for the component's actual scale (LocalSpaceScale lives on the solver).
			return Solver->CalculateBounds().TransformBy(FTransform(
				(FQuat)Solver->GetLocalSpaceRotation(),
				(FVector)Solver->GetLocalSpaceLocation()).Inverse());
		}
		return FBoxSphereBounds(ForceInit);
	}

	FDeformableSimulationProxy::FSolverRunningScope::FSolverRunningScope(FDeformableSimulationProxy& InProxy)
		: Proxy(InProxy)
	{
		checkSlow(!Proxy.bIsSolverRunning);
		Proxy.SolverThreadId = FPlatformTLS::GetCurrentThreadId();
		Proxy.bIsSolverRunning = true;
	}

	FDeformableSimulationProxy::FSolverRunningScope::~FSolverRunningScope()
	{
		Proxy.bIsSolverRunning = false;
	}

	void FDeformableSimulationProxy::SetInputBuffer(TSharedRef<const ::Chaos::Softs::FUnifiedDeformableInputBuffer> InBuffer)
	{
		if (!ensureMsgf(!bIsSolverRunning, TEXT("Deformable input buffer written while the solver is running, the frame's inputs are dropped.")))
		{
			return;  // The running step reads the buffer
		}
		InputBuffer = MoveTemp(InBuffer);
	}

	bool FDeformableSimulationProxy::IsSimulating(float DeltaTime) const
	{
		return bIsInitialized
			&& DeltaTime > 0.f
			&& ComponentAdapter.IsSimulationEnabled()
			&& !ComponentAdapter.IsSimulationSuspended();
	}

	bool FDeformableSimulationProxy::PreSimulate_GameThread(float DeltaTime)
	{
		check(IsInGameThread());
		if (!IsSimulating(DeltaTime))  // Also false until PreProcess_GameThread completed the initialization
		{
			return false;
		}
		// Cache playback short-circuit - skip async sim task spawn (mirrors cloth proxy pattern).
		if (!GameThreadAccess().GetEnableSolver())
		{
			return false;
		}
		RefreshConfigsFromComponent(bConfigsDirty.exchange(false, std::memory_order_relaxed));
		UpdatePhysicsFieldCommands_GameThread();
		RefreshCollisionSources_GameThread();
		SetInputBuffer(FillInputBuffer(DeltaTime));

		ComponentAdapter.ClearPropertyCollectionsDirtyFlags(ComponentAdapter.GetOwnerComponent().GetPredictedLODLevel());
		return true;
	}

	void FDeformableSimulationProxy::ReadFromSimulation_GameThread(float DeltaTime)
	{
		check(IsInGameThread());
		if (!bIsInitialized)
		{
			return;  // The async initialization task owns the solver
		}
		if (ComponentAdapter.IsSimulationEnabled())
		{
			// Catch sim-enabled-but-no-step frames (suspended or DeltaTime==0).
			// Note: post-async-task callers pass DeltaTime=0 too, so this fires after a successful
			// sim step; UpdateDeformableLODs is harmless then because the per-deformable LOD-equality
			// check short-circuits when the solver step already rebound the LOD.
			if (!IsSimulating(DeltaTime))
			{
				UpdateDeformableLODs();
			}
			ClearConfigsDirtyFlags();
			WriteSimulationData();
		}
		else
		{
			ResetCurrentSimulationData();
		}
	}

	void FDeformableSimulationProxy::ResetCurrentSimulationData()
	{
		check(IsInGameThread());
		CurrentSimulationData.Reset();
	}

	void FDeformableSimulationProxy::ClearConfigsDirtyFlags()
	{
		check(IsInGameThread());
		if (Solver)
		{
			const int32 LODIndex = Solver->GetSolverLOD();
			for (const TUniquePtr<::Chaos::FDeformableSimulationConfig>& Config : Configs)
			{
				if (Config->IsValidLOD(LODIndex))
				{
					Config->GetProperties(LODIndex).ClearDirtyFlags();
				}
			}
		}
	}

	void FDeformableSimulationProxy::RefreshConfigsFromComponent(bool bForceDirty)
	{
		check(IsInGameThread());
		// A forced refresh copies every LOD, otherwise only the current LOD's dirty collections are copied, like the cloth proxy
		const int32 LODIndex = bForceDirty ? INDEX_NONE : ComponentAdapter.GetOwnerComponent().GetPredictedLODLevel();

		// Config 0 is the solver-level config; subsequent configs are per-asset-model, in the same iteration order as BeginInitialization_GameThread.
		int32 ConfigIndex = 0;
		if (Configs.IsValidIndex(ConfigIndex))
		{
			Configs[ConfigIndex++]->Initialize(ComponentAdapter.GetSolverPropertyCollections(), bForceDirty, LODIndex);
		}
		for (const UDeformableAsset* const Asset : ComponentAdapter.GetAssets())
		{
			if (!Asset)
			{
				continue;
			}
			for (int32 ModelIndex = 0; ModelIndex < Asset->GetNumSimulationModels() && Configs.IsValidIndex(ConfigIndex); ++ModelIndex)
			{
				// Skip the same models as BeginInitialization_GameThread so the config indices stay aligned
				if (ComponentAdapter.GetSimulationGroupId(Asset, ModelIndex) == INDEX_NONE ||
					!ComponentAdapter.GetActiveDeformableSimulationModel(Asset, ModelIndex))
				{
					continue;
				}
				Configs[ConfigIndex++]->Initialize(ComponentAdapter.GetPropertyCollections(Asset, ModelIndex), bForceDirty, LODIndex);
			}
		}
		if (Solver && bForceDirty)
		{
			Solver->SetSolverLOD(ComponentAdapter.GetOwnerComponent().GetPredictedLODLevel());
		}
	}

	void FDeformableSimulationProxy::UpdatePhysicsFieldCommands_GameThread()
	{
		check(IsInGameThread());
		if (!Solver)
		{
			return;
		}
		const UWorld* const World = ComponentAdapter.GetOwnerComponent().GetWorld();
		if (!World || !World->PhysicsField)
		{
			return;
		}

		const FBox BoundingBox = CalculateBounds_AnyThread().GetBox().TransformBy(ComponentAdapter.GetOwnerComponent().GetComponentTransform());
		constexpr bool bIsWorldField = false;
		World->PhysicsField->FillTransientCommands(bIsWorldField, BoundingBox, (float)Solver->GetTime(), Solver->GetPerSolverField().GetTransientCommands());
		World->PhysicsField->FillPersistentCommands(bIsWorldField, BoundingBox, (float)Solver->GetTime(), Solver->GetPerSolverField().GetPersistentCommands());
	}

	void FDeformableSimulationProxy::RefreshCollisionSources_GameThread()
	{
		check(IsInGameThread());
		if (CollisionSourcesProxy)
		{
			CollisionSourcesProxy->ExtractCollisionData();
		}
	}

	void FDeformableSimulationProxy::PreProcess_GameThread(float DeltaTime, bool bForceWaitForInitialization)
	{
		check(IsInGameThread());
		TryCompleteInitialization_GameThread(bForceWaitForInitialization || bWaitForAsyncClothInitialization);  // PreSimulate_GameThread skips the step until initialized
	}

	void FDeformableSimulationProxy::PushFixedTimeStepInputs_AnyThread(float DeltaTime)
	{
		// Dataflow Editor's async caching task drives this from a worker thread.
		// Skip GT-only prep (configs/physics-field/collision-sources are frozen
		// at task setup).
		if (DeltaTime > 0.f && ComponentAdapter.IsSimulationEnabled() && !ComponentAdapter.IsSimulationSuspended())
		{
			SetInputBuffer(FillInputBuffer(DeltaTime, /*bIsInitialization=*/false, /*bFixedTimeStep=*/true));
		}
	}

	void FDeformableSimulationProxy::RefreshLatestInputBuffer_GameThread(float DeltaTime)
	{
		check(IsInGameThread());
		SetInputBuffer(FillInputBuffer(DeltaTime));
	}

	void FDeformableSimulationProxy::ForcePendingReset_GameThread()
	{
		check(IsInGameThread());
		TryCompleteInitialization_GameThread(bWaitForAsyncClothInitialization);
		bPendingTeleportReset = true;
	}

	void FDeformableSimulationProxy::PostSimulate_GameThread(TMap<int32, FClothSimulData>* OutSimulDataOverride)
	{
		ReadFromSimulation_GameThread(0.f);

		if (OutSimulDataOverride)
		{
			// Sync only the entries owned by this proxy; other simulation instances may own other keys of the same map.
			// Linked sections sharing the same asset models have their own groups, so they are synced too.
			for (const FSimulationGroup& SimulationGroup : SimulationGroups)
			{
				if (const FClothSimulData* const Data = CurrentSimulationData.Find(SimulationGroup.SimulationGroupId))
				{
					OutSimulDataOverride->FindOrAdd(SimulationGroup.SimulationGroupId) = *Data;
				}
				else
				{
					OutSimulDataOverride->Remove(SimulationGroup.SimulationGroupId);
				}
			}
		}
	}

	TSharedRef<const ::Chaos::Softs::FUnifiedDeformableInputBuffer> FDeformableSimulationProxy::FillInputBuffer(float DeltaTime, bool bIsInitialization, bool bFixedTimeStep)
	{
		using namespace ::Chaos::Softs;

		const USkinnedMeshComponent& OwnerComponent = ComponentAdapter.GetOwnerComponent();
		const TArray<const UDeformableAsset*> Assets = ComponentAdapter.GetAssets();
		const bool bHasAnyValidAsset = Assets.ContainsByPredicate([](const UDeformableAsset* Asset) { return Asset != nullptr; });

		TSharedRef<FUnifiedDeformableInputBuffer> Buffer = MakeShared<FUnifiedDeformableInputBuffer>();

		// Clamped like FClothSimulationContext, the unclamped delta time still drives the teleport detection below
		Buffer->DeltaTime = FMath::Min(DeltaTime, MaxDeltaTime);
		Buffer->bFixedTimeStep = bFixedTimeStep;

		const int32 LodIndex = OwnerComponent.GetPredictedLODLevel();
		// Always carried so the simulation keeps its LOD instead of deactivating on gated frames
		Buffer->LodIndex = LodIndex;
		Buffer->ComponentTransform = OwnerComponent.GetComponentTransform();

		// Gate the remaining inputs on sim mesh data; the accessory mesh skinning guards handle the empty bone arrays
		if (!bIsInitialization &&
			(!bHasAnyValidAsset || !ComponentAdapter.HasAnySimulationMeshData(LodIndex)))
		{
			return Buffer;
		}

		const EClothingTeleportMode ComponentTeleportMode = ComponentAdapter.GetTeleportMode();
		Buffer->bIsTeleported = IsTeleport(DeltaTime, MaxDeltaTime, ComponentTeleportMode);
		Buffer->bReset = (ComponentTeleportMode == EClothingTeleportMode::TeleportAndReset);
		if (bPendingTeleportReset)
		{
			Buffer->bIsTeleported = true;
			Buffer->bReset = true;
			bPendingTeleportReset = false;
		}

		Buffer->bResetRestLengthsWithMorphTarget = ComponentAdapter.NeedsResetRestLengths();
		if (Buffer->bResetRestLengthsWithMorphTarget)
		{
			Buffer->ResetRestLengthsMorphTargetName = ComponentAdapter.GetRestLengthsMorphTargetName();
		}

		Buffer->VelocityScale = CalculateHitchVelocityScale(DeltaTime, MaxDeltaTime, Buffer->bIsTeleported, Buffer->bReset);

		const FReferenceSkeleton* const ReferenceSkeleton = ComponentAdapter.GetReferenceSkeleton();
		int32 NumBones = ReferenceSkeleton ? ReferenceSkeleton->GetNum() : 0;

		if (USkinnedMeshComponent* const LeaderComponent = OwnerComponent.LeaderPoseComponent.Get())
		{
			const TArray<int32>& LocalLeaderBoneMap = OwnerComponent.GetLeaderBoneMap();
			if (!LocalLeaderBoneMap.Num())
			{
				Buffer->BoneTransforms.Empty(NumBones);
				Buffer->BoneTransforms.AddDefaulted(NumBones);
			}
			else
			{
				NumBones = LocalLeaderBoneMap.Num();
				Buffer->BoneTransforms.Reset(NumBones);
				Buffer->BoneTransforms.AddDefaulted(NumBones);

				if (!bIsInitialization)
				{
					const TArray<FTransform>& LeaderTransforms = LeaderComponent->GetComponentSpaceTransforms();
					for (int32 BoneIndex = 0; BoneIndex < NumBones; ++BoneIndex)
					{
						bool bFoundLeader = false;
						if (LocalLeaderBoneMap.IsValidIndex(BoneIndex))
						{
							const int32 LeaderIndex = LocalLeaderBoneMap[BoneIndex];
							if (LeaderIndex != INDEX_NONE && LeaderIndex < LeaderTransforms.Num())
							{
								Buffer->BoneTransforms[BoneIndex] = LeaderTransforms[LeaderIndex];
								bFoundLeader = true;
							}
						}
						if (!bFoundLeader && ReferenceSkeleton)
						{
							const int32 ParentIndex = ReferenceSkeleton->GetParentIndex(BoneIndex);
							Buffer->BoneTransforms[BoneIndex] =
								Buffer->BoneTransforms.IsValidIndex(ParentIndex) && ParentIndex < BoneIndex
									? Buffer->BoneTransforms[ParentIndex] * ReferenceSkeleton->GetRefBonePose()[BoneIndex]
									: ReferenceSkeleton->GetRefBonePose()[BoneIndex];
						}
					}
				}
			}
		}
		else if (!bIsInitialization)
		{
			Buffer->BoneTransforms = OwnerComponent.GetComponentSpaceTransforms();
		}
		else
		{
			Buffer->BoneTransforms.Reset(NumBones);
			Buffer->BoneTransforms.AddDefaulted(NumBones);
		}

		TArray<uint16> RequiredExtraBones;
		bool bSetRefToLocalMatricesToIdentity = true;
		if (!bIsInitialization)
		{
			for (const UDeformableAsset* const Asset : Assets)
			{
				if (!Asset)
				{
					continue;
				}
				for (int32 ModelIndex = 0; ModelIndex < Asset->GetNumSimulationModels(); ++ModelIndex)
				{
					const TSharedPtr<const FChaosDeformableSimulationModelBase> DeformableModel = ComponentAdapter.GetActiveDeformableSimulationModel(Asset, ModelIndex);
					if (DeformableModel && DeformableModel->IsValidLodIndex(LodIndex))
					{
						RequiredExtraBones.Append(DeformableModel->DeformableSimulationLodModels[LodIndex].RequiredExtraBoneIndices);
					}
				}
				bSetRefToLocalMatricesToIdentity = false;
			}
			if (!bSetRefToLocalMatricesToIdentity)
			{
				FillRefToLocalMatrices(OwnerComponent, LodIndex, RequiredExtraBones, Buffer->BoneTransforms, Buffer->RefToLocalMatrices);
			}
		}
		if (bSetRefToLocalMatricesToIdentity)
		{
			Buffer->RefToLocalMatrices.AddUninitialized(NumBones);
			for (int32 BoneIndex = 0; BoneIndex < NumBones; ++BoneIndex)
			{
				Buffer->RefToLocalMatrices[BoneIndex] = FMatrix44f::Identity;
			}
		}

		// Stage per-model curve-driven muscle activation values to push into FDeformableFleshConstraints, indexed by the deformable's solver group id.
		if (!bIsInitialization)
		{
			const TArray<TPair<FName, float>> AnimationCurveValues = ComponentAdapter.GetAnimationCurveValues();
			if (!AnimationCurveValues.IsEmpty())
			{
				for (const UDeformableAsset* const Asset : Assets)
				{
					if (!Asset)
					{
						continue;
					}
					for (int32 ModelIndex = 0; ModelIndex < Asset->GetNumSimulationModels(); ++ModelIndex)
					{
						const int32* const SolverGroupId = DeformableIndexByModel.Find(TPair<const UDeformableAsset*, int32>(Asset, ModelIndex));
						if (!SolverGroupId)
						{
							continue;  // Not simulated
						}
						const int32 GroupId = *SolverGroupId;
						const TArray<TSharedRef<const FManagedArrayCollection>>& ModelCollections = Asset->GetCollections(ModelIndex);
						if (!ModelCollections.IsValidIndex(LodIndex))
						{
							continue;
						}
						GeometryCollection::Facades::FMuscleActivationFacade MuscleActivationFacade(*ModelCollections[LodIndex]);
						if (MuscleActivationFacade.NumMuscles() == 0)
						{
							continue;
						}
						if (Buffer->MuscleActivationPerGroup.Num() <= GroupId)
						{
							Buffer->MuscleActivationPerGroup.SetNum(GroupId + 1);
						}
						FUnifiedDeformableInputBuffer::FMuscleActivationOverride& ModelOverride =
							Buffer->MuscleActivationPerGroup[GroupId];
						ModelOverride.MuscleIndices.Reserve(ModelOverride.MuscleIndices.Num() + AnimationCurveValues.Num());
						ModelOverride.MuscleActivation.Reserve(ModelOverride.MuscleActivation.Num() + AnimationCurveValues.Num());
						for (const TPair<FName, float>& AnimationCurveValue : AnimationCurveValues)
						{
							for (int32 LocalMuscleIdx : MuscleActivationFacade.FindMuscleIndexByCurveName(AnimationCurveValue.Key.ToString()))
							{
								ModelOverride.MuscleIndices.Add(LocalMuscleIdx);
								ModelOverride.MuscleActivation.Add(AnimationCurveValue.Value);
							}
						}
					}
				}
			}
		}

		const UWorld* const World = OwnerComponent.GetWorld();
		constexpr float EarthGravity = -981.f;
		Buffer->WorldGravity = FVector3f(0.f, 0.f, World ? World->GetGravityZ() : EarthGravity);

		if (World && World->Scene && World->IsGameWorld())
		{
			const FVector Position = OwnerComponent.GetComponentTransform().GetTranslation();
			float WindSpeed, WindMinGust, WindMaxGust;
			FVector WindVelocityDouble;
			World->Scene->GetWindParameters_GameThread(Position, WindVelocityDouble, WindSpeed, WindMinGust, WindMaxGust);
			Buffer->WindVelocity = FVector3f(WindVelocityDouble) * WindSpeed;
		}

		return Buffer;
	}

} // namespace UE::Chaos::Deformable
