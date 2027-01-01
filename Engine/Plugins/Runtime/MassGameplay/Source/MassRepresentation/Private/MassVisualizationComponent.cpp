// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "MassVisualizationComponent.h"
#include "AutoRTFM.h"
#include "CoreGlobals.h"
#include "Logging/LogMacros.h"
#include "MassEntitySubsystem.h"
#include "MassRepresentationSubsystem.h"
#include "MassVisualizer.h"
#include "MassRepresentationTypes.h"
#include "Engine/CollisionProfile.h"
#include "Engine/Engine.h"
#include "Engine/World.h"
#include "VisualLogger/VisualLogger.h"
#include "Engine/SkeletalMeshSocket.h"
#include "HAL/IConsoleManager.h"
#include "SkinnedAssetEngineFunctions.h"

#include UE_INLINE_GENERATED_CPP_BY_NAME(MassVisualizationComponent)


DECLARE_CYCLE_STAT(TEXT("Mass Visualization EndVisualChanges"), STAT_Mass_VisualizationComponent_EndVisualChanges, STATGROUP_Mass);

//---------------------------------------------------------------
// UMassVisualizationComponent
//---------------------------------------------------------------

/** Applies animation batch data (AutoPlay, BlendSpace, and Manual layers) to a single ASTPDI track.
 *  Shared by the update and add paths in EndVisualChanges(). Returns the desired anim index for this entity,
 *  or the raw AutoPlay sequence index if the ASTPDI track could not be resolved. */
static int32 ApplyAnimationBatchData(
	UAnimSequenceTransformProviderDataInstance& ASTPDI,
	FMassInstancedSkinnedMeshComponentSharedData::FEntityToTrackIdMap& TrackMap,
	const FMassEntityHandle EntityHandle,
	const FAnimSequenceTrackAutoPlayData& AutoPlayData,
	TConstArrayView<FMassBlendSpaceLayerData> BlendSpaceLayers,
	TConstArrayView<FMassManualLayerData> ManualLayers,
	Experimental::TRobinHoodHashMap<FMassEntityHandle, FMassSkinnedMeshResolvedAnimState>& ResolvedAnimStates)
{
	// The track stores play rates as FFloat16, so an exact comparison against the authored float never settles.
	constexpr float PlayRateEpsilon = 0.01f;

	bool bAlreadyPresent = false;
	Experimental::FHashElementId TrackElementId = TrackMap.FindOrAddId(EntityHandle, 0, bAlreadyPresent);
	int32 TrackId = INDEX_NONE;
	if (bAlreadyPresent)
	{
		TrackId = TrackMap.GetByElementId(TrackElementId).Value;
		if (ASTPDI.GetSequenceIndex(TrackId, 0) != AutoPlayData.SequenceIndex)
		{
			ASTPDI.SetAutoPlayData(TrackId, 0, AutoPlayData);
		}
		// If the sequence index hasn't changed check the AutoPlayData.PlayRate as this can change at runtime and we need to adjust the ISKM/ASTPD to match. 
		else if (!FMath::IsNearlyEqual(ASTPDI.GetPlayRate(TrackId, 0), AutoPlayData.PlayRate, PlayRateEpsilon)) 
		{
			ASTPDI.SetPlayRate(TrackId, 0, AutoPlayData.PlayRate);
		}
	}
	else
	{
		TrackId = TrackMap.GetByElementId(TrackElementId).Value = ASTPDI.AllocateTrack();
		ASTPDI.SetAutoPlayData(TrackId, 0, AutoPlayData);
	}

	// Build a bitmask of layer indices currently provided by this entity. The provider caps its layer
	// count at ASTP_MAX_ANIM_SEQUENCE_LAYERS, well inside the uint32 mask.
	uint32 ProvidedLayerMask = 0;
	const int32 NumLayers = ASTPDI.GetNumLayers();

	// BlendSpace layers
	for (const FMassBlendSpaceLayerData& LayerEntry : BlendSpaceLayers)
	{
		const int32 LayerIndex = LayerEntry.LayerIndex;
		if (!ensureMsgf(LayerIndex > 0 && LayerIndex < NumLayers,
			TEXT("BlendSpace LayerIndex %d is outside the %d layers this provider has (layer 0 is reserved for AutoPlayData), entry ignored"),
			LayerIndex, NumLayers))
		{
			continue;
		}

		checkf((ProvidedLayerMask & (1u << LayerIndex)) == 0, TEXT("BlendSpace LayerIndex %d Collision, Validate ISKM Layering Setup"), LayerIndex);
		ProvidedLayerMask |= (1u << LayerIndex);

		// A new blend space or loop mode needs the full write. Position and play rate go through the
		// cheap path below, and the track owns them once written.
		bool bDataWritten;
		if (!bAlreadyPresent
			|| ASTPDI.GetBlendSpaceIndex(TrackId, LayerIndex) != LayerEntry.Data.BlendSpaceIndex
			|| ASTPDI.GetLoopMode(TrackId, LayerIndex) != LayerEntry.Data.LoopMode)
		{
			bDataWritten = ASTPDI.SetBlendSpaceData(TrackId, LayerIndex, LayerEntry.Data);
		}
		else
		{
			const EAnimSequenceTrackMode TrackMode = ASTPDI.GetTrackMode(TrackId, LayerIndex);
			bDataWritten = ensureMsgf((TrackMode == EAnimSequenceTrackMode::BlendSpace), TEXT("Invalid Blendspace Track Data for LayerIndex %d "), LayerIndex);
			if (bDataWritten)
			{
				ASTPDI.SetBlendSpacePosition(TrackId, LayerIndex, LayerEntry.Data.BlendPosition);

				if (!FMath::IsNearlyEqual(ASTPDI.GetPlayRate(TrackId, LayerIndex), LayerEntry.Data.PlayRate, PlayRateEpsilon))
				{
					ASTPDI.SetPlayRate(TrackId, LayerIndex, LayerEntry.Data.PlayRate);
				}
			}
		}

		// A failed write leaves whatever the track held before, so hold the layer silent instead of giving
		// a stale animation the requested weight.
		ASTPDI.SetLayerWeight(TrackId, LayerIndex, bDataWritten ? LayerEntry.GetWeight() : 0.0f);
	}

	// Manual layers
	for (const FMassManualLayerData& LayerEntry : ManualLayers)
	{
		const int32 LayerIndex = LayerEntry.LayerIndex;
		if (!ensureMsgf(LayerIndex > 0 && LayerIndex < NumLayers,
			TEXT("Manual LayerIndex %d is outside the %d layers this provider has (layer 0 is reserved for AutoPlayData), entry ignored"),
			LayerIndex, NumLayers))
		{
			continue;
		}

		checkf((ProvidedLayerMask & (1u << LayerIndex)) == 0, TEXT("Manual LayerIndex %d Collision, Validate ISKM Layering Setup"), LayerIndex);
		ProvidedLayerMask |= (1u << LayerIndex);

		// A new sequence or loop mode needs the full write. SetManualPosition below wraps against the
		// mode the track already holds.
		bool bDataWritten;
		if (!bAlreadyPresent
			|| ASTPDI.GetSequenceIndex(TrackId, LayerIndex) != LayerEntry.Data.SequenceIndex
			|| ASTPDI.GetLoopMode(TrackId, LayerIndex) != LayerEntry.Data.LoopMode)
		{
			bDataWritten = ASTPDI.SetManualData(TrackId, LayerIndex, LayerEntry.Data);
		}
		else
		{
			const EAnimSequenceTrackMode TrackMode = ASTPDI.GetTrackMode(TrackId, LayerIndex);
			bDataWritten = ensureMsgf((TrackMode == EAnimSequenceTrackMode::Manual), TEXT("Invalid Manual Track Data for LayerIndex %d "), LayerIndex);
			if (bDataWritten)
			{
				ASTPDI.SetManualPosition(TrackId, LayerIndex, LayerEntry.Data.Position);
			}
		}

		// A failed write leaves whatever the track held before, so hold the layer silent instead of giving
		// a stale animation the requested weight.
		ASTPDI.SetLayerWeight(TrackId, LayerIndex, bDataWritten ? LayerEntry.GetWeight() : 0.0f);
	}

	// Zero weight on any non-AutoPlay layer that this entity no longer provides. A freshly allocated track
	// seeds every layer at full weight, so this has to run on the allocating frame too.
	for (int32 LayerIndex = 1; LayerIndex < NumLayers; ++LayerIndex)
	{
		if (ProvidedLayerMask & (1u << LayerIndex))
		{
			continue;
		}

		// SetLayerWeight dirties the track whether or not the value changed, and nothing else here touches
		// an unprovided layer. Skipping the already-zeroed ones keeps them out of the render thread patch.
		if (ASTPDI.GetTrackMode(TrackId, LayerIndex) != EAnimSequenceTrackMode::AutoPlay
			&& ASTPDI.GetLayerWeight(TrackId, LayerIndex) != 0.0f)
		{
			ASTPDI.SetLayerWeight(TrackId, LayerIndex, 0.0f);
		}
	}

	// Readback resolved animation state for UAF handoff
	const TArray<FAnimSequenceTransformProviderSequence>& Sequences = ASTPDI.GetSequences();
	const int32 ResolvedSequenceIndex = ASTPDI.GetSequenceIndex(TrackId, 0);
	FMassSkinnedMeshResolvedAnimState State = {
		.SequenceIndex = ResolvedSequenceIndex,
		.Position = ASTPDI.GetPosition(TrackId, 0).TargetPosition,
		.PlayRate = ASTPDI.GetPlayRate(TrackId, 0),
		.AnimSequence = Sequences.IsValidIndex(ResolvedSequenceIndex) ? Sequences[ResolvedSequenceIndex].Sequence.Get() : nullptr
	};
	bool bAnimStatePresent = false;
	Experimental::FHashElementId AnimStateElementId = ResolvedAnimStates.FindOrAddId(EntityHandle, FMassSkinnedMeshResolvedAnimState(), bAnimStatePresent);
	ResolvedAnimStates.GetByElementId(AnimStateElementId).Value = State;

	return TrackId;
}

/** Queues the entity's track for deallocation. The resolved anim state is dropped once no mesh holds a track for the entity. */
static void ReleaseAnimationTrack(
	FMassInstancedSkinnedMeshComponentSharedData::FEntityToTrackIdMap& TrackMap,
	const FMassEntityHandle EntityHandle,
	TArray<int32>& OutTracksToRelease,
	const FMassInstancedSkinnedMeshComponentSharedDataMap& AllSharedData,
	Experimental::TRobinHoodHashMap<FMassEntityHandle, FMassSkinnedMeshResolvedAnimState>& ResolvedAnimStates)
{
	const Experimental::FHashElementId TrackElementId = TrackMap.FindId(EntityHandle);
	if (TrackElementId.IsValid())
	{
		OutTracksToRelease.Add(TrackMap.GetByElementId(TrackElementId).Value);
		TrackMap.RemoveByElementId(TrackElementId);

		const Experimental::FHashElementId AnimStateElementId = ResolvedAnimStates.FindId(EntityHandle);
		if (AnimStateElementId.IsValid() && !AllSharedData.HasAnimationTrackForEntity(EntityHandle))
		{
			ResolvedAnimStates.RemoveByElementId(AnimStateElementId);
		}
	}
}

namespace UE::Mass::Representation
{
	static float GISKMTrackReleaseDelaySeconds = 0.5f;
	static FAutoConsoleVariableRef CVarISKMTrackReleaseDelaySeconds(
		TEXT("mass.representation.ISKM.TrackReleaseDelaySeconds"),
		GISKMTrackReleaseDelaySeconds,
		TEXT("Seconds an instanced skinned mesh keeps the animation track of an entity that stopped being batched into it. ")
		TEXT("An entity that returns within this time keeps its animation phase. The time is world time, so it stops while paused and scales with dilation. ")
		TEXT("A kept track still references its last sequence, so call UMassVisualizationComponent::ReleaseKeptTracksOnSequence before releasing a runtime sequence. ")
		TEXT("0 releases the track immediately."));

	static bool bConstructISKMComponentsOnRegistration = true;
	static FAutoConsoleVariableRef CVarISKMConstructComponentsOnRegistration(
		TEXT("mass.representation.ISKM.ConstructComponentsOnRegistration"),
		bConstructISKMComponentsOnRegistration,
		TEXT("When a skinned mesh desc is registered where UMassVisualizationComponent::CanConstructSkinnedMeshComponentsNow allows it, ")
		TEXT("build its components and LOD ranges right away instead of at the next UMassVisualizationComponent::BeginVisualChanges, ")
		TEXT("so an entity switched to it renders the same frame."));

#if !UE_BUILD_SHIPPING
	static int32 GISKMForceMinimumAllowedLOD = INDEX_NONE;

	static void OnISKMForceMinimumAllowedLODChanged(IConsoleVariable*);

	static FAutoConsoleVariableRef CVarISKMForceMinimumAllowedLOD(
		TEXT("mass.representation.ISKM.ForceMinimumAllowedLOD"),
		GISKMForceMinimumAllowedLOD,
		TEXT("Raises the render LOD floor on every Mass instanced skinned mesh component. Any value at or ")
		TEXT("below 0 uses the per-mesh MinimumAllowedLOD authored in the visualization desc, so 0 and -1 ")
		TEXT("both mean off. Recreates render state per component when changed, so this is for debug and ")
		TEXT("perf comparisons only."),
		FConsoleVariableDelegate::CreateStatic(&OnISKMForceMinimumAllowedLODChanged),
		ECVF_Cheat);
#endif // !UE_BUILD_SHIPPING

	/** Authored floor, raised by the debug cvar when that is set to a positive value. */
	static int32 GetEffectiveISKMMinimumAllowedLOD(const int32 DescMinimumAllowedLOD)
	{
#if !UE_BUILD_SHIPPING
		return GISKMForceMinimumAllowedLOD >= 0 ? FMath::Max(DescMinimumAllowedLOD, GISKMForceMinimumAllowedLOD) : DescMinimumAllowedLOD;
#else
		return DescMinimumAllowedLOD;
#endif
	}

	/**
	 * Applies the effective floor, returning whether it changed so callers can skip a redundant render
	 * state recreate. Sets the fields directly rather than calling OverrideMinLOD, which clamps against
	 * render data that is not resolved yet during async compile and would discard the floor.
	 * ComputeMinLOD applies the same clamp at proxy build time. Note MinLodModel is also read raw by
	 * AnimUpdateRateTick when bShouldUseMinLod is set, so this raises the anim update rate floor too.
	 */
	static bool ApplyISKMMinimumAllowedLOD(UInstancedSkinnedMeshComponent& Component, const int32 DescMinimumAllowedLOD)
	{
		const int32 EffectiveMinimumAllowedLOD = GetEffectiveISKMMinimumAllowedLOD(DescMinimumAllowedLOD);
		const bool bShouldOverrideMinLod = EffectiveMinimumAllowedLOD > 0;

		// Recomputed from the class default and the desc rather than accumulated, so Mass is the sole
		// writer of these two fields on the components it constructs (the only ones reaching here, since
		// ConstructSkinnedMeshComponentsForDesc is the only path populating the shared data map). Nothing on
		// UInstancedSkinnedMeshComponent enforces that. Maxing against the class default keeps the floor
		// raise-only, and an effective 0 restores it.
		const UInstancedSkinnedMeshComponent& Defaults = *GetDefault<UInstancedSkinnedMeshComponent>(Component.GetClass());
		const int32 AuthoredMinLodModel = Defaults.bOverrideMinLod ? Defaults.MinLodModel : 0;
		const int32 TargetMinLodModel = bShouldOverrideMinLod ? FMath::Max(EffectiveMinimumAllowedLOD, AuthoredMinLodModel) : Defaults.MinLodModel;
		const bool bTargetOverrideMinLod = bShouldOverrideMinLod || Defaults.bOverrideMinLod;

		if (Component.MinLodModel == TargetMinLodModel && Component.bOverrideMinLod == bTargetOverrideMinLod)
		{
			return false;
		}

		Component.MinLodModel = TargetMinLodModel;
		Component.bOverrideMinLod = bTargetOverrideMinLod;
		return true;
	}

#if !UE_BUILD_SHIPPING
	static void OnISKMForceMinimumAllowedLODChanged(IConsoleVariable*)
	{
		// Delegates fire on whichever thread called Set(), and the sweep is game thread only. The cvar
		// itself is already assigned by now, so components constructed later still pick up the new floor.
		if (!ensureMsgf(IsInGameThread(), TEXT("mass.representation.ISKM.ForceMinimumAllowedLOD was set off the game thread; ignoring.")))
		{
			return;
		}

		if (GEngine == nullptr)
		{
			return;
		}

		// Game worlds only, so toggling this during PIE leaves the editor and preview worlds alone.
		for (const FWorldContext& WorldContext : GEngine->GetWorldContexts())
		{
			const UWorld* World = WorldContext.World();
			if (World == nullptr || !World->IsGameWorld())
			{
				continue;
			}

			// Derived representation subsystems register separately and each owns its own visualizer.
			World->ForEachSubsystem<UMassRepresentationSubsystem>([](UMassRepresentationSubsystem* RepresentationSubsystem)
				{
					if (UMassVisualizationComponent* VisualizationComponent = RepresentationSubsystem->GetVisualizationComponent())
					{
						VisualizationComponent->RefreshInstancedSkinnedMeshMinimumAllowedLOD();
					}
				});
		}
	}
#endif // !UE_BUILD_SHIPPING
}  // UE::Mass::Representation

namespace UE::Mass::Representation::Private
{
	/** Offset of an attached instance from the parent bone: child bone alignment, then LocalTransform, then the parent socket. */
	static FTransform3f ComputeAttachmentSocketOffset(const UInstancedSkinnedMeshComponent& ParentComponent
		, const UInstancedSkinnedMeshComponent& ChildComponent
		, const FName SocketName
		, const FName ChildBoneName
		, const FTransform& LocalTransform)
	{
		// SocketName can be a socket or a bone, and a bone has no socket offset.
		FTransform3f SocketOffset = FTransform3f::Identity;
		if (const USkinnedAsset* ParentAsset = ParentComponent.GetSkinnedAsset())
		{
			if (const USkeletalMeshSocket* MeshSocket = ParentAsset->GetPartial<FSkinnedAssetEngineFunctions>().FindSocket(SocketName))
			{
				SocketOffset = FTransform3f(FQuat4f(MeshSocket->RelativeRotation.Quaternion()), FVector3f(MeshSocket->RelativeLocation));
			}
		}

		// Without a child bone, the child's root aligns to the socket.
		FTransform3f ChildBoneOffset = FTransform3f::Identity;
		if (ChildBoneName != NAME_None)
		{
			if (const USkinnedAsset* ChildAsset = ChildComponent.GetSkinnedAsset())
			{
				const int32 ChildBoneIndex = ChildAsset->GetRefSkeleton().FindBoneIndex(ChildBoneName);
				if (ChildBoneIndex != INDEX_NONE)
				{
					TConstArrayView<FMatrix44f> ChildInvRefMatrices = ChildAsset->GetRefBasesInvMatrix();
					if (ChildInvRefMatrices.IsValidIndex(ChildBoneIndex))
					{
						ChildBoneOffset = FTransform3f(ChildInvRefMatrices[ChildBoneIndex]);
					}
				}
				else
				{
					UE_LOGF(LogMassRepresentation, Warning, "ResolveBoneAttachments: AttachChildBoneName '%ls' not found on '%ls'",
						*ChildBoneName.ToString(), *ChildAsset->GetPathName());
				}
			}
		}

		FTransform3f SocketLocalOffset = ChildBoneOffset;
		if (!LocalTransform.Equals(FTransform::Identity))
		{
			SocketLocalOffset = SocketLocalOffset * FTransform3f(LocalTransform);
		}
		return SocketLocalOffset * SocketOffset;
	}
}  // UE::Mass::Representation::Private

void UMassVisualizationComponent::PostInitProperties()
{
	Super::PostInitProperties();
	if (HasAnyFlags(RF_ClassDefaultObject) == false)
	{
		if (GetOuter())
		{
			ensureMsgf(GetOuter()->GetClass()->IsChildOf(AMassVisualizer::StaticClass()), TEXT("UMassVisualizationComponent should only be added to AMassVisualizer-like instances"));
		}
	}
}

PRAGMA_DISABLE_DEPRECATION_WARNINGS
FStaticMeshInstanceVisualizationDescHandle UMassVisualizationComponent::FindOrAddVisualDesc(const FStaticMeshInstanceVisualizationDesc& Desc)
{
	return FStaticMeshInstanceVisualizationDescHandle();
}

FStaticMeshInstanceVisualizationDescHandle UMassVisualizationComponent::AddVisualDescWithISMComponent(const FStaticMeshInstanceVisualizationDesc& Desc, UInstancedStaticMeshComponent& ISMComponent)
{
	return FStaticMeshInstanceVisualizationDescHandle();
}

FStaticMeshInstanceVisualizationDescHandle UMassVisualizationComponent::AddVisualDescWithISMComponents(const FStaticMeshInstanceVisualizationDesc& Desc, TArrayView<TObjectPtr<UInstancedStaticMeshComponent>> ISMComponents)
{
	return FStaticMeshInstanceVisualizationDescHandle();
}

const FMassISMCSharedData* UMassVisualizationComponent::GetISMCSharedDataForDescriptionIndex(const int32 DescriptionIndex) const
{
	return nullptr;
}

const FMassISMCSharedData* UMassVisualizationComponent::GetISMCSharedDataForInstancedStaticMesh(const UInstancedStaticMeshComponent* ISMC) const
{
	return nullptr;
}

void UMassVisualizationComponent::ForEachVisibleStaticMeshVisual(const TFunctionRef<void(const UStaticMesh&, int32)> Callback) const
{
}

void UMassVisualizationComponent::RemoveVisualDesc(const FStaticMeshInstanceVisualizationDescHandle VisualizationHandle)
{
}

void UMassVisualizationComponent::ProcessRemoves(UInstancedStaticMeshComponent& ISMComponent, FMassISMCSharedData& SharedData, const bool bUpdateNavigation)
{
}

void UMassVisualizationComponent::HandleChangesWithExternalIDTracking(UInstancedStaticMeshComponent& ISMComponent, FMassISMCSharedData& SharedData)
{
}

bool UMassVisualizationComponent::HandleMassEngineChangesWithExternalIDTracking(FMassEntityManager& EntityManager, FMassISMCSharedData& SharedData)
{
	return false;
}

FMassEntityManager* UMassVisualizationComponent::GetMassEntityManager() const
{
	const UWorld* World = GetWorld();
	if (World == nullptr)
	{
		return nullptr;
	}
	if (UMassEntitySubsystem* EntitySubsystem = World->GetSubsystem<UMassEntitySubsystem>())
	{
		// Check subsystem initialization rather than World->bIsTearingDown so EndPlay still destroys MassEngine groups.
		// Deinitialize calls running after UMassEntitySubsystem::Deinitialize return nullptr cleanly.
		if (EntitySubsystem->GetInitializationState().bInitializeCalled)
		{
			return &EntitySubsystem->GetMutableEntityManager();
		}
	}
	return nullptr;
}

void UMassVisualizationComponent::ConstructStaticMeshComponents()
{
}

void UMassVisualizationComponent::BuildLODSignificanceForInfo(FMassInstancedStaticMeshInfo& Info
	, const TConstArrayView<FISMCSharedDataKey> StaticMeshRefKeys)
{
}

FStaticMeshInstanceVisualizationDescHandle UMassVisualizationComponent::AddInstancedStaticMeshInfo(const FStaticMeshInstanceVisualizationDesc& Desc)
{
	return FStaticMeshInstanceVisualizationDescHandle();
}
PRAGMA_ENABLE_DEPRECATION_WARNINGS

void UMassVisualizationComponent::ClearAllVisualInstances()
{
	{
		UE_MT_SCOPED_WRITE_ACCESS(InstancedStaticMeshInfosDetector);
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		ISMComponentMap.Reset();
		ISMCSharedData.Reset();
		InstancedSMComponentsRequiringConstructing.Reset();
		InstancedStaticMeshInfos.Reset();
		InstancedStaticMeshInfosFreeIndices.Reset();
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}

	UE_MT_SCOPED_WRITE_ACCESS(InstancedSkinnedMeshInfosDetector);

	for (int32 SharedDataIndex = 0; SharedDataIndex < InstancedSkinnedMeshComponentSharedData.Num(); ++SharedDataIndex)
	{
		if (UInstancedSkinnedMeshComponent* InstancedSkinnedMeshComponent = InstancedSkinnedMeshComponentSharedData.GetAtIndex(SharedDataIndex).GetMutableInstancedSkinnedMeshComponent())
		{
			InstancedSkinnedMeshComponent->ClearInstances();
			InstancedSkinnedMeshComponent->DestroyComponent();
		}
	}

	InstancedSkinnedMeshComponentMap.Reset();
	MeshDescToInstancedSkinnedMeshComponentMap.Reset();
	InstancedSkinnedMeshComponentSharedData.Reset();
	InstancedSkinnedMeshComponentsRequiringConstructing.Reset();
	InstancedSkinnedMeshInfos.Reset();
	InstancedSkinnedMeshInfosFreeIndices.Reset();
	ResolvedAnimStates.Empty();
	++ClearAllCount;
}

void UMassVisualizationComponent::DirtyVisuals()
{
	UE_MT_SCOPED_WRITE_ACCESS(InstancedSkinnedMeshInfosDetector);
	for (FMassInstancedSkinnedMeshInfo& Info : InstancedSkinnedMeshInfos)
	{
		for (TWeakObjectPtr<UInstancedSkinnedMeshComponent> InstancedSkinnedMeshComponent : Info.InstancedSkinnedMeshComponents)
		{
			if (InstancedSkinnedMeshComponent.IsValid())
			{
				InstancedSkinnedMeshComponent->MarkRenderStateDirty();
			}
		}
	}
}

void UMassVisualizationComponent::BeginVisualChanges()
{
	TRACE_CPUPROFILER_EVENT_SCOPE_STR("MassVisualizationComponent BeginVisualChanges")

	// Conditionally construct skinned mesh components
	if (InstancedSkinnedMeshComponentsRequiringConstructing.Num())
	{
		ConstructSkinnedMeshComponents();
		InstancedSkinnedMeshComponentsRequiringConstructing.Reset();
	}
}

void UMassVisualizationComponent::EndVisualChanges()
{
	TRACE_CPUPROFILER_EVENT_SCOPE_STR("MassVisualizationComponent EndVisualChanges")
	SCOPE_CYCLE_COUNTER(STAT_Mass_VisualizationComponent_EndVisualChanges);

	UE::Mass::Representation::ResetVisualizationInstanceStatsIfNeeded();

	// Batch update gathered instance transforms
	int32 PendingAttachmentCount = 0;
	// Detaching waits for every component's removals, so children removed in the same frame are skipped.
	TArray<TPair<FInstancedSkinnedMeshComponentSharedDataKey, TArray<FMassEntityHandle>>> RemovedParentEntities;
	const UWorld* World = GetWorld();
	const double CurrentWorldTime = World ? World->GetTimeSeconds() : 0.0;
	const double TrackReleaseDelaySeconds = FMath::Max(0.0f, UE::Mass::Representation::GISKMTrackReleaseDelaySeconds);
	for (FMassInstancedSkinnedMeshComponentSharedDataMap::FDirtyIterator It(InstancedSkinnedMeshComponentSharedData); It; ++It)
	{
		FMassInstancedSkinnedMeshComponentSharedData& SharedData = *It;

		UInstancedSkinnedMeshComponent* InstancedSkinnedMeshComponent = SharedData.GetMutableInstancedSkinnedMeshComponent();

		// @todo need to check validity this way since Mass used to rely on the assumption that all the ISM components used were
		// under its control. That's no longer the case, but the system has not been updated to take that into consideration.
		// This is a temporary fix. 
		if (IsValid(InstancedSkinnedMeshComponent))
		{
			{
				UAnimSequenceTransformProviderDataInstance* ASTPDI = Cast<UAnimSequenceTransformProviderDataInstance>(InstancedSkinnedMeshComponent->GetTransformProvider());

				// Process all removes.
				ProcessRemovesForComponent(*InstancedSkinnedMeshComponent, SharedData);

				const int32 NumCustomDataFloats = SharedData.MeshInstanceCustomFloats.Num() / (FMath::Max(1, SharedData.EntitiesRequiringUpdate.Num()));

				// Ensure InstanceCustomData is passed if NumCustomDataFloats > 0. If it is, also make sure
				// its length is NumCustomDataFloats * InstanceTransforms.Num()
				ensure(NumCustomDataFloats == 0 || (SharedData.MeshInstanceCustomFloats.Num() == NumCustomDataFloats * SharedData.EntitiesRequiringUpdate.Num()));
				InstancedSkinnedMeshComponent->SetNumCustomDataFloats(NumCustomDataFloats);
				TArray<FMassEntityHandle>& EntityHandlesWithPendingUpdates = SharedData.EntitiesRequiringUpdate;
				{
					// Loop over all the instances in the update and 
					// 1. Sort the data such that all Adds are last
					// 2. Remove any duplicates (unsure if they may exist)
					FMassInstancedSkinnedMeshComponentSharedData::FEntityToPrimitiveIdMap& SharedIdMap = SharedData.GetMutableEntityToPrimitiveIdMap();
					FMassInstancedSkinnedMeshComponentSharedData::FEntityToTrackIdMap& TrackMap = SharedData.GetMutableEntityToTrackMap();
					// Filter out all updates & duplicate adds
					TBitArray<> Unprocessed;
					Unprocessed.SetNum(SharedIdMap.GetMaxIndex(), true);
					// Process interval

					TConstArrayView<FTransform> PrevInstanceTransforms = SharedData.GetMeshInstancePrevTransforms();
					TConstArrayView<FTransform> InstanceTransforms = SharedData.GetMeshInstanceTransformsArray();
					TConstArrayView<FAnimSequenceTrackAutoPlayData> InstanceAutoplayData = SharedData.GetMeshInstanceAutoPlayData();
					TConstArrayView<TArray<FMassBlendSpaceLayerData, TInlineAllocator<1>>> InstanceBlendSpaceLayers = SharedData.GetMeshInstanceBlendSpaceLayers();
					TConstArrayView<TArray<FMassManualLayerData, TInlineAllocator<1>>> InstanceManualLayers = SharedData.GetMeshInstanceManualLayers();

					// Empty animation data is valid for transform-only meshes.
					const bool bAnimationDataMatchesTransforms = InstanceAutoplayData.IsEmpty()
						|| InstanceAutoplayData.Num() == EntityHandlesWithPendingUpdates.Num();
					ensureMsgf(bAnimationDataMatchesTransforms,
						TEXT("Animation data count (%d) does not match batched transform count (%d). ")
						TEXT("Call AddBatchedAnimationData for every entity passed to AddBatchedTransform."),
						InstanceAutoplayData.Num(), EntityHandlesWithPendingUpdates.Num());

					TConstArrayView<float> CustomDataFloats = SharedData.GetMeshInstanceCustomFloats();

					struct FAddItem
					{
						Experimental::FHashElementId ElementId;
						int32 IDIndex;
					};
					TArray<FAddItem> ToAdd;
					ToAdd.Reserve(EntityHandlesWithPendingUpdates.Num());
					for (int32 IDIndex = 0; IDIndex < EntityHandlesWithPendingUpdates.Num(); ++IDIndex)
					{
						bool bWasAlreadyInMap = false;
						Experimental::FHashElementId ElementId = SharedIdMap.FindOrAddId(EntityHandlesWithPendingUpdates[IDIndex], FPrimitiveInstanceId{ INDEX_NONE }, bWasAlreadyInMap);

						// if it was already in the map, it may be a duplicate if we have processed it already
						bool bIsDuplicate = bWasAlreadyInMap && !Unprocessed[ElementId.GetIndex()];
						if (bIsDuplicate)
						{
							continue;
						}

						FPrimitiveInstanceId Id = SharedIdMap.GetByElementId(ElementId).Value;
						if (!Id.IsValid())
						{
							check(!bWasAlreadyInMap);
							ToAdd.Emplace(FAddItem{ ElementId, IDIndex });
						}
						else
						{
							ensure(InstanceTransforms.IsValidIndex(IDIndex));
							InstancedSkinnedMeshComponent->SetInstanceTransform(Id, InstanceTransforms[IDIndex]);
							if (!PrevInstanceTransforms.IsEmpty())
							{
								InstancedSkinnedMeshComponent->SetInstancePrevTransform(Id, PrevInstanceTransforms[IDIndex]);
							}
							if (InstanceAutoplayData.IsValidIndex(IDIndex))
							{
								int32 DesiredAnimIndex = -1;
								int32 CurrentAnimIndex = -1;
								if (ASTPDI)
								{
									DesiredAnimIndex = ApplyAnimationBatchData(
									*ASTPDI, TrackMap,
									EntityHandlesWithPendingUpdates[IDIndex],
									InstanceAutoplayData[IDIndex],
									InstanceBlendSpaceLayers[IDIndex],
									InstanceManualLayers[IDIndex],
									ResolvedAnimStates);
								}
								else
								{
									DesiredAnimIndex = InstanceAutoplayData[IDIndex].SequenceIndex;
								}

								if (InstancedSkinnedMeshComponent->GetInstanceAnimationIndex(Id,CurrentAnimIndex) && CurrentAnimIndex != DesiredAnimIndex)
								{
									InstancedSkinnedMeshComponent->SetInstanceAnimationIndex(Id, DesiredAnimIndex);
								}
							}
							if (!CustomDataFloats.IsEmpty())
							{
								InstancedSkinnedMeshComponent->SetCustomData(Id, MakeArrayView(CustomDataFloats.GetData() + IDIndex * NumCustomDataFloats, NumCustomDataFloats));
							}
						}

						// Make sure we have enough space to track the already processed IDs
						Unprocessed.SetNum(SharedIdMap.GetMaxIndex(), true);
						Unprocessed[ElementId.GetIndex()] = false;
					}
					// Collect unwanted items & remove
					TArray<FPrimitiveInstanceId> RemovedInstancedSkinnedMeshInstanceIds;
					RemovedInstancedSkinnedMeshInstanceIds.Reserve(Unprocessed.Num());
					TArray<FMassEntityHandle> RemovedEntities;
					{
						for (TConstSetBitIterator<> BitIt(Unprocessed); BitIt; ++BitIt)
						{
							Experimental::FHashElementId ElementId(BitIt.GetIndex());
							if (SharedIdMap.ContainsElementId(ElementId))
							{
								const TPair<const FMassEntityHandle, FPrimitiveInstanceId>& Entry = SharedIdMap.GetByElementId(ElementId);
								const FMassEntityHandle EntityHandle = Entry.Key;
								const FPrimitiveInstanceId InstanceId = Entry.Value;
								check(InstanceId.IsValid());
								if (TrackReleaseDelaySeconds > 0.0 && TrackMap.FindId(EntityHandle).IsValid())
								{
									SharedData.TrackReleaseTimes.Add(EntityHandle, CurrentWorldTime + TrackReleaseDelaySeconds);
								}
								else
								{
									ReleaseAnimationTrack(TrackMap, EntityHandle, SharedData.TracksToRelease, InstancedSkinnedMeshComponentSharedData, ResolvedAnimStates);
								}
								if (!SharedData.AttachmentChildKeys.IsEmpty())
								{
									RemovedEntities.Add(EntityHandle);
								}
								SharedIdMap.RemoveByElementId(ElementId);
								RemovedInstancedSkinnedMeshInstanceIds.Add(InstanceId);
							}
						}
						INC_DWORD_STAT_BY(STAT_Mass_VisualizationComponent_InstancesRemovedNum, RemovedInstancedSkinnedMeshInstanceIds.Num());
						if (!RemovedEntities.IsEmpty())
						{
							RemovedParentEntities.Emplace(FInstancedSkinnedMeshComponentSharedDataKey(InstancedSkinnedMeshComponent)
								, MoveTemp(RemovedEntities));
						}
						// RemoveInstances calls Modify() even for an empty list, once per component per frame.
						if (!RemovedInstancedSkinnedMeshInstanceIds.IsEmpty())
						{
							InstancedSkinnedMeshComponent->RemoveInstances(RemovedInstancedSkinnedMeshInstanceIds);
						}
					}
					// Process deferred adds.
					for (FAddItem AddItem : ToAdd)
					{
						FPrimitiveInstanceId Id = InstancedSkinnedMeshComponent->AddInstance(InstanceTransforms[AddItem.IDIndex], 0);
						check(!SharedIdMap.GetByElementId(AddItem.ElementId).Value.IsValid());
						SharedIdMap.GetByElementId(AddItem.ElementId).Value = Id;

						// A returning entity reclaims the track it kept through its release delay.
						if (!SharedData.TrackReleaseTimes.IsEmpty())
						{
							SharedData.TrackReleaseTimes.Remove(SharedIdMap.GetByElementId(AddItem.ElementId).Key);
						}

						if (SharedData.IsAttachmentChild())
						{
							SharedData.EntitiesRequiringAttachmentUpdate.Add(SharedIdMap.GetByElementId(AddItem.ElementId).Key);
							++PendingAttachmentCount;
						}

						if (!PrevInstanceTransforms.IsEmpty())
						{
							InstancedSkinnedMeshComponent->SetInstancePrevTransform(Id, PrevInstanceTransforms[AddItem.IDIndex]);
						}
						if (!CustomDataFloats.IsEmpty())
						{
							InstancedSkinnedMeshComponent->SetCustomData(Id, MakeArrayView(CustomDataFloats.GetData() + AddItem.IDIndex * NumCustomDataFloats, NumCustomDataFloats));
						}
						if (InstanceAutoplayData.IsValidIndex(AddItem.IDIndex))
						{
							int32 DesiredAnimIndex = -1;
							int32 CurrentAnimIndex = -1;
							const FMassEntityHandle EntityHandle = SharedIdMap.GetByElementId(AddItem.ElementId).Key;
							if (ASTPDI)
							{
								DesiredAnimIndex = ApplyAnimationBatchData(
								*ASTPDI, TrackMap,
								EntityHandle,
								InstanceAutoplayData[AddItem.IDIndex],
								InstanceBlendSpaceLayers[AddItem.IDIndex],
								InstanceManualLayers[AddItem.IDIndex],
								ResolvedAnimStates);
							}
							else
							{
								DesiredAnimIndex = InstanceAutoplayData[AddItem.IDIndex].SequenceIndex;
							}

							if (InstancedSkinnedMeshComponent->GetInstanceAnimationIndex(Id,CurrentAnimIndex) && CurrentAnimIndex != DesiredAnimIndex)
							{
								InstancedSkinnedMeshComponent->SetInstanceAnimationIndex(Id, DesiredAnimIndex);
							}
						}
					}

					for (TMap<FMassEntityHandle, double>::TIterator ReleaseIt = SharedData.TrackReleaseTimes.CreateIterator(); ReleaseIt; ++ReleaseIt)
					{
						if (CurrentWorldTime >= ReleaseIt.Value())
						{
							ReleaseAnimationTrack(TrackMap, ReleaseIt.Key(), SharedData.TracksToRelease, InstancedSkinnedMeshComponentSharedData, ResolvedAnimStates);
							ReleaseIt.RemoveCurrent();
						}
					}
					// note that we're not clearing the dirty flag on purpose - these components require constant updates
				}

				if (ASTPDI)
				{
					for (const int32 TrackId : SharedData.TracksToRelease)
					{
						ASTPDI->DeallocateTrack(TrackId);
					}
				}
				SharedData.TracksToRelease.Reset();
			}

			// bump the touch counter so that anyone caching data based on contents of this SharedData can detect the change
			++SharedData.ComponentInstanceIdTouchCounter;
		}
		SharedData.ResetAccumulatedData();
	}

	for (const TPair<FInstancedSkinnedMeshComponentSharedDataKey, TArray<FMassEntityHandle>>& ParentRemovals : RemovedParentEntities)
	{
		if (const FMassInstancedSkinnedMeshComponentSharedData* const ParentSharedData
			= InstancedSkinnedMeshComponentSharedData.GetDataForKey(ParentRemovals.Key))
		{
			DetachChildInstances(*ParentSharedData, ParentRemovals.Value);
		}
	}

	// Run attachment resolution if attachment children were added this frame, or if any child SharedData
	// still has queued entities: detached from a removed parent this frame, or waiting on a parent instance from an earlier one.
	bool bHasPendingAttachments = (PendingAttachmentCount > 0);
	if (!bHasPendingAttachments)
	{
		for (int32 Idx = 0; Idx < InstancedSkinnedMeshComponentSharedData.Num(); ++Idx)
		{
			const FMassInstancedSkinnedMeshComponentSharedData* SharedDataPtr = InstancedSkinnedMeshComponentSharedData.GetDataForIndex(Idx);
			if (SharedDataPtr && SharedDataPtr->IsAttachmentChild() && !SharedDataPtr->EntitiesRequiringAttachmentUpdate.IsEmpty())
			{
				bHasPendingAttachments = true;
				break;
			}
		}
	}

	if (bHasPendingAttachments)
	{
		ResolveBoneAttachments();
	}
}

FSkinnedMeshInstanceVisualizationDescHandle UMassVisualizationComponent::FindOrAddSkinnedMeshInstanceVisualDesc(const FSkinnedMeshInstanceVisualizationDesc& Desc)
{
	UE_MT_SCOPED_WRITE_ACCESS(InstancedSkinnedMeshInfosDetector);
	// First check to see if we already have a matching Desc already and reuse / return that
	// Note: FSkinnedMeshInstanceVisualizationDescHandle(int32) handles the INDEX_NONE case here, generating an invalid handle in this case
	FSkinnedMeshInstanceVisualizationDescHandle VisualDescHandle(InstancedSkinnedMeshInfos.IndexOfByPredicate([&Desc](const FMassInstancedSkinnedMeshInfo& Info) { return Info.GetDesc() == Desc; }));
	if (!VisualDescHandle.IsValid())
	{
		if (Desc.IsValid())
		{
			ValidateSkinnedMeshAttachmentConfig(Desc.Meshes, ANSI_TO_TCHAR(__FUNCTION__));

			for (const FMassSkinnedMeshInstanceVisualizationMeshDesc& MeshDesc : Desc.Meshes)
			{
				if (MeshDesc.Asset != nullptr && MeshDesc.InstancedSkinnedMeshComponentClass)
				{
					// if we've already encountered MeshDesc in the past MeshDescToInstancedSkinnedMeshComponentMap already contains information
					// about actual Instanced Mesh Component used to represent it, and at the same time indicates the SharedData data
					// tied to it. Regardless we need to process all MeshDesc instances here so that we have all the 
					// data ready when ConstructSkinnedMeshComponentsForDesc builds the desc, immediately where
					// CanConstructSkinnedMeshComponentsNow allows it, otherwise at the next BeginVisualChanges.
					// @todo: MeshDescToInstancedSkinnedMeshComponentMap is keyed on raw uint32 hash, so hash collisions
					// will silently merge two different descs under one key regardless of operator==. Rekey on the
					// MeshDesc itself (or a handle) in a follow-up CL to eliminate this risk.
					MeshDescToInstancedSkinnedMeshComponentMap.FindOrAdd(GetTypeHash(MeshDesc), FInstancedSkinnedMeshComponentSharedDataKey());
				}
			}

			VisualDescHandle = AddInstancedSkinnedMeshInfo(Desc);
			check(VisualDescHandle.IsValid());

			if (CanConstructSkinnedMeshComponentsNow())
			{
				TArray<UInstancedSkinnedMeshComponent*> TransientInstancedSkinnedMeshComponents;
				ConstructSkinnedMeshComponentsForDesc(VisualDescHandle, TransientInstancedSkinnedMeshComponents);
			}
			else
			{
				// VisualDescHandle is a valid handle now, but there's initialization pending, performed in ConstructSkinnedMeshComponents
				InstancedSkinnedMeshComponentsRequiringConstructing.Add(VisualDescHandle);
			}
		}
		else
		{
			UE_LOGF(LogMassRepresentation, Warning, "%s: invalid FSkinnedMeshInstanceVisualizationDesc passed in. Check the contained meshes.", __FUNCTION__);
		}
	}
	// A desc registered while CanConstructSkinnedMeshComponentsNow did not allow it stays unbuilt until BeginVisualChanges,
	// so it is built on this lookup.
	// An invalid Desc equals every freed slot, hence the IsValid check.
	else if (InstancedSkinnedMeshInfos[VisualDescHandle.ToIndex()].InstancedSkinnedMeshComponents.IsEmpty()
		&& Desc.IsValid()
		&& CanConstructSkinnedMeshComponentsNow())
	{
		TArray<UInstancedSkinnedMeshComponent*> TransientInstancedSkinnedMeshComponents;
		ConstructSkinnedMeshComponentsForDesc(VisualDescHandle, TransientInstancedSkinnedMeshComponents);
	}

	if (VisualDescHandle.IsValid())
	{
		// A new registration keeps a pinned desc that was waiting for its last unpin.
		InstancedSkinnedMeshInfos[VisualDescHandle.ToIndex()].bRemovalPending = false;
	}

	return VisualDescHandle;
}

PRAGMA_DISABLE_DEPRECATION_WARNINGS
FSkinnedMeshInstanceVisualizationDescHandle UMassVisualizationComponent::AddSkinnedMeshInstanceVisualDescWithComponent(const FSkinnedMeshInstanceVisualizationDesc& Desc, UInstancedSkinnedMeshComponent& InstancedSkinnedMeshComponent)
{
	return FSkinnedMeshInstanceVisualizationDescHandle();
}

FSkinnedMeshInstanceVisualizationDescHandle UMassVisualizationComponent::AddSkinnedMeshInstanceVisualDescWithComponents(const FSkinnedMeshInstanceVisualizationDesc& Desc, TArrayView<TObjectPtr<UInstancedSkinnedMeshComponent>> InstancedSkinnedMeshComponents)
{
	return FSkinnedMeshInstanceVisualizationDescHandle();
}

void UMassVisualizationComponent::HandleChangesWithExternalIDTrackingForComponent(UInstancedSkinnedMeshComponent& InstancedSkinnedMeshComponent, FMassInstancedSkinnedMeshComponentSharedData& SharedData)
{
}
PRAGMA_ENABLE_DEPRECATION_WARNINGS

const FMassInstancedSkinnedMeshComponentSharedData* UMassVisualizationComponent::GetSharedDataForDescriptionIndex(const int32 DescriptionIndex) const
{
	return InstancedSkinnedMeshComponentSharedData.GetDataForIndex(DescriptionIndex);
}

const FMassInstancedSkinnedMeshComponentSharedData* UMassVisualizationComponent::GetSharedDataForInstancedSkinnedMeshComponent(const UInstancedSkinnedMeshComponent* InstancedSkinnedMeshComponent) const
{
	return InstancedSkinnedMeshComponentSharedData.GetDataForKey(InstancedSkinnedMeshComponent);
}

void UMassVisualizationComponent::ReleaseKeptTracksOnSequence(const UAnimSequenceTransformProviderDataInstance* TransformProvider, const int32 SequenceIndex)
{
	if (TransformProvider == nullptr || SequenceIndex == INDEX_NONE)
	{
		return;
	}

	for (int32 DataIndex = 0; DataIndex < InstancedSkinnedMeshComponentSharedData.Num(); ++DataIndex)
	{
		FMassInstancedSkinnedMeshComponentSharedData& SharedData = InstancedSkinnedMeshComponentSharedData.GetAtIndex(DataIndex);
		const UInstancedSkinnedMeshComponent* InstancedSkinnedMeshComponent = SharedData.GetMutableInstancedSkinnedMeshComponent();
		UAnimSequenceTransformProviderDataInstance* ASTPDI = InstancedSkinnedMeshComponent ? Cast<UAnimSequenceTransformProviderDataInstance>(InstancedSkinnedMeshComponent->GetTransformProvider()) : nullptr;
		if (ASTPDI != TransformProvider)
		{
			continue;
		}

		if (SharedData.TrackReleaseTimes.IsEmpty())
		{
			break;
		}

		FMassInstancedSkinnedMeshComponentSharedData::FEntityToTrackIdMap& TrackMap = SharedData.GetMutableEntityToTrackMap();
		const int32 NumLayers = ASTPDI->GetNumLayers();
		const int32 FirstReleasedTrack = SharedData.TracksToRelease.Num();
		for (TMap<FMassEntityHandle, double>::TIterator ReleaseIt = SharedData.TrackReleaseTimes.CreateIterator(); ReleaseIt; ++ReleaseIt)
		{
			const Experimental::FHashElementId TrackElementId = TrackMap.FindId(ReleaseIt.Key());
			if (!TrackElementId.IsValid())
			{
				continue;
			}

			const int32 TrackId = TrackMap.GetByElementId(TrackElementId).Value;
			bool bUsesSequence = false;
			for (int32 LayerIndex = 0; LayerIndex < NumLayers && !bUsesSequence; ++LayerIndex)
			{
				const EAnimSequenceTrackMode TrackMode = ASTPDI->GetTrackMode(TrackId, LayerIndex);
				bUsesSequence = (TrackMode == EAnimSequenceTrackMode::AutoPlay || TrackMode == EAnimSequenceTrackMode::Manual)
					&& ASTPDI->GetSequenceIndex(TrackId, LayerIndex) == SequenceIndex;
			}

			if (bUsesSequence)
			{
				ReleaseAnimationTrack(TrackMap, ReleaseIt.Key(), SharedData.TracksToRelease, InstancedSkinnedMeshComponentSharedData, ResolvedAnimStates);
				ReleaseIt.RemoveCurrent();
			}
		}

		for (int32 ReleasedIndex = FirstReleasedTrack; ReleasedIndex < SharedData.TracksToRelease.Num(); ++ReleasedIndex)
		{
			ASTPDI->DeallocateTrack(SharedData.TracksToRelease[ReleasedIndex]);
		}
		SharedData.TracksToRelease.SetNum(FirstReleasedTrack);
		break;
	}
}

void UMassVisualizationComponent::RemoveSkinnedMeshInstanceVisualDesc(const FSkinnedMeshInstanceVisualizationDescHandle VisualizationHandle)
{
	UE_MT_SCOPED_WRITE_ACCESS(InstancedSkinnedMeshInfosDetector);

	if (!ensure(InstancedSkinnedMeshInfos.IsValidIndex(VisualizationHandle.ToIndex())))
	{
		return;
	}

	if (!ensureMsgf(!InstancedSkinnedMeshInfosFreeIndices.Contains(VisualizationHandle)
		, TEXT("Trying to remove visualization data that has already been cleaned")))
	{
		return;
	}

	FMassInstancedSkinnedMeshInfo& Info = InstancedSkinnedMeshInfos[VisualizationHandle.ToIndex()];
	if (Info.PinCount > 0)
	{
		Info.bRemovalPending = true;
		return;
	}

	FreeSkinnedMeshInstanceVisualDesc(VisualizationHandle);
}

void UMassVisualizationComponent::PinSkinnedMeshInstanceVisualDesc(const FSkinnedMeshInstanceVisualizationDescHandle VisualizationHandle)
{
	UE_MT_SCOPED_WRITE_ACCESS(InstancedSkinnedMeshInfosDetector);

	if (ensure(InstancedSkinnedMeshInfos.IsValidIndex(VisualizationHandle.ToIndex())))
	{
		++InstancedSkinnedMeshInfos[VisualizationHandle.ToIndex()].PinCount;
	}
}

void UMassVisualizationComponent::UnpinSkinnedMeshInstanceVisualDesc(const FSkinnedMeshInstanceVisualizationDescHandle VisualizationHandle)
{
	UE_MT_SCOPED_WRITE_ACCESS(InstancedSkinnedMeshInfosDetector);

	if (!ensure(InstancedSkinnedMeshInfos.IsValidIndex(VisualizationHandle.ToIndex())))
	{
		return;
	}

	FMassInstancedSkinnedMeshInfo& Info = InstancedSkinnedMeshInfos[VisualizationHandle.ToIndex()];
	if (!ensureMsgf(Info.PinCount > 0, TEXT("Unpinning a skinned mesh desc that is not pinned")))
	{
		return;
	}

	--Info.PinCount;
	if (Info.PinCount == 0 && Info.bRemovalPending)
	{
		FreeSkinnedMeshInstanceVisualDesc(VisualizationHandle);
	}
}

void UMassVisualizationComponent::FreeSkinnedMeshInstanceVisualDesc(const FSkinnedMeshInstanceVisualizationDescHandle VisualizationHandle)
{
	FMassInstancedSkinnedMeshInfo& Info = InstancedSkinnedMeshInfos[VisualizationHandle.ToIndex()];
	// A built desc can have no LOD significance ranges, and it still holds a reference on each of its components.
	if (!Info.InstancedSkinnedMeshComponents.IsEmpty())
	{
		TArray<FInstancedSkinnedMeshComponentSharedDataKey, TInlineAllocator<32>> RemovedChildKeys;
		for (TWeakObjectPtr<UInstancedSkinnedMeshComponent> InstancedSkinnedMeshComponent : InstancedSkinnedMeshInfos[VisualizationHandle.ToIndex()].InstancedSkinnedMeshComponents)
		{
			if (!InstancedSkinnedMeshComponent.IsValid())
			{
				// Component was already GC'd - skip cleanup for this entry
				continue;
			}

			// Mesh entries with the same GetTypeHash, in this or other descs, share this component, so only its last user
			// drops its shared data. The component itself stays registered.
			FMassInstancedSkinnedMeshComponentSharedData* const SharedData =
				InstancedSkinnedMeshComponentSharedData.Find(InstancedSkinnedMeshComponent.Get());
			if (SharedData && SharedData->OnInstancedSkinnedMeshComponentReferenceReleased() > 0)
			{
				continue;
			}

			const bool bValidKey = InstancedSkinnedMeshComponentMap.Remove(InstancedSkinnedMeshComponent.Get()) > 0;
			checkf(bValidKey, TEXT("Failed to find Instanced Mesh in InstancedSkinnedMeshComponentMap, path: %s"),
				*InstancedSkinnedMeshComponent->GetPathName());

			if (SharedData)
			{
				FMassInstancedSkinnedMeshComponentSharedData::FEntityToTrackIdMap& TrackMap = SharedData->GetMutableEntityToTrackMap();
				TArray<FMassEntityHandle> TrackedEntities;
				TrackedEntities.Reserve(TrackMap.Num());
				for (const TPair<const FMassEntityHandle, int32>& TrackEntry : TrackMap)
				{
					TrackedEntities.Add(TrackEntry.Key);
				}
				for (const FMassEntityHandle TrackedEntity : TrackedEntities)
				{
					ReleaseAnimationTrack(TrackMap, TrackedEntity, SharedData->TracksToRelease, InstancedSkinnedMeshComponentSharedData, ResolvedAnimStates);
				}

				if (UAnimSequenceTransformProviderDataInstance* ASTPDI = Cast<UAnimSequenceTransformProviderDataInstance>(InstancedSkinnedMeshComponent->GetTransformProvider()))
				{
					for (const int32 TrackId : SharedData->TracksToRelease)
					{
						ASTPDI->DeallocateTrack(TrackId);
					}
				}

				if (SharedData->IsAttachmentChild())
				{
					RemovedChildKeys.Add(FInstancedSkinnedMeshComponentSharedDataKey(InstancedSkinnedMeshComponent.Get()));
				}
			}

			InstancedSkinnedMeshComponentSharedData.Remove(InstancedSkinnedMeshComponent.Get());
		}

		// Surviving parents, including this desc's shared ones, can list these children.
		if (!RemovedChildKeys.IsEmpty())
		{
			for (int32 SharedDataIndex = 0; SharedDataIndex < InstancedSkinnedMeshComponentSharedData.Num(); ++SharedDataIndex)
			{
				FMassInstancedSkinnedMeshComponentSharedData& ParentSharedData = InstancedSkinnedMeshComponentSharedData.GetAtIndex(SharedDataIndex);
				TArray<FInstancedSkinnedMeshComponentSharedDataKey>& ChildKeys = ParentSharedData.AttachmentChildKeys;
				for (const FInstancedSkinnedMeshComponentSharedDataKey RemovedChildKey : RemovedChildKeys)
				{
					ChildKeys.RemoveSwap(RemovedChildKey, EAllowShrinking::No);
				}
			}
		}
	}
	else 
	{
		ensureMsgf(Info.GetDesc().Meshes.Num() == 0, TEXT("Trying to remove visualization data that has already been cleaned"));
	}

	// Always Reset - even if !IsValid() (components not constructed), the Desc can still hold
	// strong TObjectPtr refs to GFP-owned assets that must be released.
	Info.Reset();
	InstancedSkinnedMeshInfosFreeIndices.Add(VisualizationHandle);
}

void UMassVisualizationComponent::ResolveBoneAttachments()
{
	TRACE_CPUPROFILER_EVENT_SCOPE_STR("MassVisualizationComponent ResolveBoneAttachments");

	for (int32 InfoIdx = 0; InfoIdx < InstancedSkinnedMeshInfos.Num(); ++InfoIdx)
	{
		const FMassInstancedSkinnedMeshInfo& MeshInfo = InstancedSkinnedMeshInfos[InfoIdx];
		if (!MeshInfo.IsValid())
		{
			continue;
		}

		for (int32 MeshIdx = 0; MeshIdx < MeshInfo.Desc.Meshes.Num(); ++MeshIdx)
		{
			const FMassSkinnedMeshInstanceVisualizationMeshDesc& MeshDesc = MeshInfo.Desc.Meshes[MeshIdx];
			if (MeshDesc.AttachParentMeshIndex == INDEX_NONE)
			{
				continue;
			}

			if (!MeshInfo.InstancedSkinnedMeshComponents.IsValidIndex(MeshIdx) ||
				!MeshInfo.InstancedSkinnedMeshComponents.IsValidIndex(MeshDesc.AttachParentMeshIndex))
			{
				continue;
			}

			// InstancedSkinnedMeshComponents[i] corresponds 1:1 with Desc.Meshes[i].
			// This invariant is established in ConstructSkinnedMeshComponentsForDesc.
			UInstancedSkinnedMeshComponent* ChildComp = MeshInfo.InstancedSkinnedMeshComponents[MeshIdx].Get();
			UInstancedSkinnedMeshComponent* ParentComp = MeshInfo.InstancedSkinnedMeshComponents[MeshDesc.AttachParentMeshIndex].Get();
			if (!ChildComp || !ParentComp)
			{
				continue;
			}

			FMassInstancedSkinnedMeshComponentSharedData* ChildSharedData =
				InstancedSkinnedMeshComponentSharedData.Find(FInstancedSkinnedMeshComponentSharedDataKey(ChildComp));
			if (!ChildSharedData)
			{
				continue;
			}

			// The add path queues every attachment child, and a child without a socket never attaches.
			if (MeshDesc.AttachSocketName == NAME_None)
			{
				ChildSharedData->EntitiesRequiringAttachmentUpdate.Reset();
				continue;
			}

			// Move pending entities to a local so we can iterate without aliasing issues.
			TArray<FMassEntityHandle> EntitiesToAttach = MoveTemp(ChildSharedData->EntitiesRequiringAttachmentUpdate);
			ChildSharedData->EntitiesRequiringAttachmentUpdate.Reset();
			if (EntitiesToAttach.IsEmpty())
			{
				continue;
			}

			const FMassInstancedSkinnedMeshComponentSharedData* ParentSharedData =
				InstancedSkinnedMeshComponentSharedData.GetDataForKey(FInstancedSkinnedMeshComponentSharedDataKey(ParentComp));
			if (!ParentSharedData)
			{
				// Parent not available yet, re-queue all entities for next frame.
				ChildSharedData->EntitiesRequiringAttachmentUpdate = MoveTemp(EntitiesToAttach);
				continue;
			}

			const FMassInstancedSkinnedMeshComponentSharedData::FEntityToPrimitiveIdMap& ChildIdMap = ChildSharedData->GetEntityToPrimitiveIdMap();
			const FMassInstancedSkinnedMeshComponentSharedData::FEntityToPrimitiveIdMap& ParentIdMap = ParentSharedData->GetEntityToPrimitiveIdMap();

			// Per asset, so computed once for every entity.
			const FTransform3f SocketLocalOffset = UE::Mass::Representation::Private::ComputeAttachmentSocketOffset(*ParentComp
				, *ChildComp
				, MeshDesc.AttachSocketName
				, MeshDesc.AttachChildBoneName
				, MeshDesc.LocalTransform);

			bool bLocalOffsetApplied = false;
			for (const FMassEntityHandle& EntityHandle : EntitiesToAttach)
			{
				const FPrimitiveInstanceId* ChildIdPtr = ChildIdMap.Find(EntityHandle);
				if (!ChildIdPtr || !ChildIdPtr->IsValid())
				{
					continue;
				}

				const FPrimitiveInstanceId ChildId = *ChildIdPtr;

				// Skip if already attached
				const int32 ExistingSocket = ChildComp->GetInstanceBoneAttachmentSocketIndex(ChildId);
				if (ExistingSocket != INDEX_NONE)
				{
					continue;
				}

				// Find parent instance for same entity (can fail if parent has a narrower LOD range
				// or hasn't been added yet this frame).
				const FPrimitiveInstanceId* ParentId = ParentIdMap.Find(EntityHandle);
				if (!ParentId || !ParentId->IsValid())
				{
					// Re-queue for next frame in case the parent instance appears later.
					ChildSharedData->EntitiesRequiringAttachmentUpdate.Add(EntityHandle);
					continue;
				}

				ChildComp->SetInstanceBoneAttachment(ChildId, *ParentId, ParentComp, MeshDesc.AttachSocketName);

				// Apply the pre-computed local offset once (all entities share the same socket).
				if (!bLocalOffsetApplied)
				{
					const int32 SocketIdx = ChildComp->GetInstanceBoneAttachmentSocketIndex(ChildId);
					if (SocketIdx != INDEX_NONE)
					{
						ChildComp->SetBoneAttachmentSocketLocalOffset(
							SocketIdx,
							SocketLocalOffset.GetTranslation(),
							SocketLocalOffset.GetRotation());
						bLocalOffsetApplied = true;
					}
				}
			}
		}
	}

	ResolveEntityAttachments();
}

void UMassVisualizationComponent::ResolveEntityAttachments()
{
	for (int32 ChildIndex = 0; ChildIndex < InstancedSkinnedMeshComponentSharedData.Num(); ++ChildIndex)
	{
		FMassInstancedSkinnedMeshComponentSharedData& ChildSharedData = InstancedSkinnedMeshComponentSharedData.GetAtIndex(ChildIndex);
		UInstancedSkinnedMeshComponent* const ChildComponent = ChildSharedData.GetMutableInstancedSkinnedMeshComponent();
		if (ChildSharedData.EntitiesRequiringAttachmentUpdate.IsEmpty() || ChildComponent == nullptr)
		{
			continue;
		}
		if (ChildSharedData.EntityAttachmentParents.IsEmpty())
		{
			if (!ChildSharedData.bIsAttachmentChild)
			{
				ChildSharedData.EntitiesRequiringAttachmentUpdate.Reset();
			}
			continue;
		}

		TArray<FMassEntityHandle> EntitiesToAttach = MoveTemp(ChildSharedData.EntitiesRequiringAttachmentUpdate);
		ChildSharedData.EntitiesRequiringAttachmentUpdate.Reset();
		const FMassInstancedSkinnedMeshComponentSharedData::FEntityToPrimitiveIdMap& ChildIdMap = ChildSharedData.GetEntityToPrimitiveIdMap();
		// One socket per parent component, so each socket's offset is computed once per pass.
		TArray<int32, TInlineAllocator<32>> OffsetSocketIndices;

		for (const FMassEntityHandle Entity : EntitiesToAttach)
		{
			const FInstancedSkinnedMeshComponentSharedDataKey* const ParentKey = ChildSharedData.EntityAttachmentParents.Find(Entity);
			if (ParentKey == nullptr && ChildSharedData.bIsAttachmentChild)
			{
				// Queued for the parent in its own desc, which the desc pass resolves.
				ChildSharedData.EntitiesRequiringAttachmentUpdate.Add(Entity);
				continue;
			}

			const FPrimitiveInstanceId* const ChildId = ChildIdMap.Find(Entity);
			if (ParentKey == nullptr || ChildId == nullptr || !ChildId->IsValid()
				|| ChildComponent->GetInstanceBoneAttachmentSocketIndex(*ChildId) != INDEX_NONE)
			{
				continue;
			}

			// SetEntityAttachment requires built components, so a missing parent was removed with its desc.
			FMassInstancedSkinnedMeshComponentSharedData* const ParentSharedData = InstancedSkinnedMeshComponentSharedData.Find(*ParentKey);
			UInstancedSkinnedMeshComponent* const ParentComponent = ParentSharedData
				? ParentSharedData->GetMutableInstancedSkinnedMeshComponent()
				: nullptr;
			if (ParentComponent == nullptr)
			{
				continue;
			}

			const FPrimitiveInstanceId* const ParentId = ParentSharedData->GetEntityToPrimitiveIdMap().Find(Entity);
			if (ParentId == nullptr || !ParentId->IsValid())
			{
				ChildSharedData.EntitiesRequiringAttachmentUpdate.Add(Entity);
				continue;
			}

			const int32 SocketIndex = ChildComponent->SetInstanceBoneAttachment(*ChildId, *ParentId, ParentComponent
				, ChildSharedData.EntityAttachmentSocketName);
			if (SocketIndex != INDEX_NONE && !OffsetSocketIndices.Contains(SocketIndex))
			{
				OffsetSocketIndices.Add(SocketIndex);
				const FTransform3f SocketLocalOffset = UE::Mass::Representation::Private::ComputeAttachmentSocketOffset(*ParentComponent
					, *ChildComponent
					, ChildSharedData.EntityAttachmentSocketName
					, ChildSharedData.EntityAttachmentChildBoneName
					, ChildSharedData.LocalTransform);
				ChildComponent->SetBoneAttachmentSocketLocalOffset(SocketIndex, SocketLocalOffset.GetTranslation(), SocketLocalOffset.GetRotation());
			}
		}
	}
}

bool UMassVisualizationComponent::SetEntityAttachment(const FMassEntityHandle Entity
	, const FSkinnedMeshInstanceVisualizationDescHandle ChildHandle
	, const FSkinnedMeshInstanceVisualizationDescHandle ParentHandle
	, TConstArrayView<int32> ParentMeshIndices)
{
	check(IsInGameThread());
	UE_MT_SCOPED_READ_ACCESS(InstancedSkinnedMeshInfosDetector);

	if (!InstancedSkinnedMeshInfos.IsValidIndex(ChildHandle.ToIndex()) || !InstancedSkinnedMeshInfos.IsValidIndex(ParentHandle.ToIndex()))
	{
		return false;
	}
	const FMassInstancedSkinnedMeshInfo& ChildInfo = InstancedSkinnedMeshInfos[ChildHandle.ToIndex()];
	const FMassInstancedSkinnedMeshInfo& ParentInfo = InstancedSkinnedMeshInfos[ParentHandle.ToIndex()];
	if (!ChildInfo.IsValid() || !ParentInfo.IsValid() || ParentMeshIndices.Num() != ChildInfo.InstancedSkinnedMeshComponents.Num())
	{
		return false;
	}
	for (int32 ChildMeshIndex = 0; ChildMeshIndex < ParentMeshIndices.Num(); ++ChildMeshIndex)
	{
		const int32 ParentMeshIndex = ParentMeshIndices[ChildMeshIndex];
		if (!ParentInfo.InstancedSkinnedMeshComponents.IsValidIndex(ParentMeshIndex)
			|| !ParentInfo.InstancedSkinnedMeshComponents[ParentMeshIndex].IsValid()
			|| ChildInfo.Desc.Meshes[ChildMeshIndex].AttachSocketName == NAME_None
			|| ChildInfo.Desc.Meshes[ChildMeshIndex].AttachParentMeshIndex != INDEX_NONE
			|| (ChildHandle == ParentHandle && ParentMeshIndex == ChildMeshIndex))
		{
			return false;
		}
	}

	for (int32 ChildMeshIndex = 0; ChildMeshIndex < ChildInfo.InstancedSkinnedMeshComponents.Num(); ++ChildMeshIndex)
	{
		UInstancedSkinnedMeshComponent* const ChildComponent = ChildInfo.InstancedSkinnedMeshComponents[ChildMeshIndex].Get();
		FMassInstancedSkinnedMeshComponentSharedData* const ChildSharedData = ChildComponent
			? InstancedSkinnedMeshComponentSharedData.Find(FInstancedSkinnedMeshComponentSharedDataKey(ChildComponent))
			: nullptr;
		const int32 ParentMeshIndex = ParentMeshIndices[ChildMeshIndex];
		const FInstancedSkinnedMeshComponentSharedDataKey ParentKey(ParentInfo.InstancedSkinnedMeshComponents[ParentMeshIndex].Get());
		FMassInstancedSkinnedMeshComponentSharedData* const ParentSharedData = InstancedSkinnedMeshComponentSharedData.Find(ParentKey);
		if (ChildSharedData == nullptr || ParentSharedData == nullptr)
		{
			continue;
		}

		const FInstancedSkinnedMeshComponentSharedDataKey* const RecordedParentKey = ChildSharedData->EntityAttachmentParents.Find(Entity);
		if (RecordedParentKey == nullptr || *RecordedParentKey != ParentKey)
		{
			const FPrimitiveInstanceId* const ChildId = ChildSharedData->GetEntityToPrimitiveIdMap().Find(Entity);
			if (RecordedParentKey != nullptr && ChildId != nullptr && ChildId->IsValid()
				&& ChildComponent->GetInstanceBoneAttachmentSocketIndex(*ChildId) != INDEX_NONE)
			{
				ChildComponent->ClearInstanceBoneAttachment(*ChildId);
			}
			ChildSharedData->EntityAttachmentParents.Add(Entity, ParentKey);
			ParentSharedData->AttachmentChildKeys.AddUnique(FInstancedSkinnedMeshComponentSharedDataKey(ChildComponent));
		}
		ChildSharedData->EntitiesRequiringAttachmentUpdate.Add(Entity);
	}
	return true;
}

void UMassVisualizationComponent::ClearEntityAttachment(const FMassEntityHandle Entity, const FSkinnedMeshInstanceVisualizationDescHandle ChildHandle)
{
	check(IsInGameThread());
	UE_MT_SCOPED_READ_ACCESS(InstancedSkinnedMeshInfosDetector);

	if (!InstancedSkinnedMeshInfos.IsValidIndex(ChildHandle.ToIndex()))
	{
		return;
	}

	const FMassInstancedSkinnedMeshInfo& ChildInfo = InstancedSkinnedMeshInfos[ChildHandle.ToIndex()];
	for (const TWeakObjectPtr<UInstancedSkinnedMeshComponent>& WeakChildComponent : ChildInfo.InstancedSkinnedMeshComponents)
	{
		UInstancedSkinnedMeshComponent* const ChildComponent = WeakChildComponent.Get();
		FMassInstancedSkinnedMeshComponentSharedData* const ChildSharedData = ChildComponent
			? InstancedSkinnedMeshComponentSharedData.Find(FInstancedSkinnedMeshComponentSharedDataKey(ChildComponent))
			: nullptr;
		if (ChildSharedData == nullptr || ChildSharedData->EntityAttachmentParents.Remove(Entity) == 0)
		{
			continue;
		}

		ChildSharedData->EntitiesRequiringAttachmentUpdate.Remove(Entity);

		const FPrimitiveInstanceId* const ChildId = ChildSharedData->GetEntityToPrimitiveIdMap().Find(Entity);
		if (ChildId != nullptr && ChildId->IsValid() && ChildComponent->GetInstanceBoneAttachmentSocketIndex(*ChildId) != INDEX_NONE)
		{
			ChildComponent->ClearInstanceBoneAttachment(*ChildId);
		}
	}
}

void UMassVisualizationComponent::ProcessRemovesForComponent(UInstancedSkinnedMeshComponent& InstancedSkinnedMeshComponent, FMassInstancedSkinnedMeshComponentSharedData& SharedData)
{
	if (!SharedData.GetEntitiesRequiringRemoval().IsEmpty())
	{
		FMassInstancedSkinnedMeshComponentSharedData::FEntityToPrimitiveIdMap& SharedIdMap = SharedData.GetMutableEntityToPrimitiveIdMap();
		FMassInstancedSkinnedMeshComponentSharedData::FEntityToTrackIdMap& SharedTrackMap = SharedData.GetMutableEntityToTrackMap();

		INC_DWORD_STAT_BY(STAT_Mass_VisualizationComponent_InstancesRemovedNum, SharedData.GetEntitiesRequiringRemoval().Num());

		TConstArrayView<FMassEntityHandle> EntityHandles = SharedData.GetEntitiesRequiringRemoval();
		DetachChildInstances(SharedData, EntityHandles);

		TArray<FPrimitiveInstanceId> InstancedSkinnedMeshInstanceIds;
		InstancedSkinnedMeshInstanceIds.Reserve(EntityHandles.Num());

		// Translate Mass IDs to Instanced Mesh IDs
		for (const FMassEntityHandle MassInstanceId : EntityHandles)
		{
			Experimental::FHashElementId ElementId = SharedIdMap.FindId(MassInstanceId);
			if (ElementId.IsValid())
			{
				FPrimitiveInstanceId InstanceId = SharedIdMap.GetByElementId(ElementId).Value;
				check(InstanceId.IsValid());
				SharedIdMap.RemoveByElementId(ElementId);
				InstancedSkinnedMeshInstanceIds.Add(InstanceId);
			}
			ReleaseAnimationTrack(SharedTrackMap, MassInstanceId, SharedData.TracksToRelease, InstancedSkinnedMeshComponentSharedData, ResolvedAnimStates);
			SharedData.TrackReleaseTimes.Remove(MassInstanceId);
		}

		InstancedSkinnedMeshComponent.RemoveInstances(InstancedSkinnedMeshInstanceIds);
	}
}

void UMassVisualizationComponent::DetachChildInstances(const FMassInstancedSkinnedMeshComponentSharedData& ParentSharedData
	, TConstArrayView<FMassEntityHandle> RemovedEntities)
{
	if (ParentSharedData.AttachmentChildKeys.IsEmpty() || RemovedEntities.IsEmpty())
	{
		return;
	}

	const FInstancedSkinnedMeshComponentSharedDataKey ParentKey(ParentSharedData.GetInstancedSkinnedMeshComponent());
	for (const FInstancedSkinnedMeshComponentSharedDataKey ChildKey : ParentSharedData.AttachmentChildKeys)
	{
		FMassInstancedSkinnedMeshComponentSharedData* const ChildSharedData = InstancedSkinnedMeshComponentSharedData.Find(ChildKey);
		UInstancedSkinnedMeshComponent* const ChildComponent = ChildSharedData ? ChildSharedData->GetMutableInstancedSkinnedMeshComponent() : nullptr;
		if (ChildComponent == nullptr)
		{
			continue;
		}

		const FMassInstancedSkinnedMeshComponentSharedData::FEntityToPrimitiveIdMap& ChildIdMap = ChildSharedData->GetEntityToPrimitiveIdMap();
		for (const FMassEntityHandle Entity : RemovedEntities)
		{
			const FPrimitiveInstanceId* const ChildId = ChildIdMap.Find(Entity);
			if (ChildId == nullptr || !ChildId->IsValid() || ChildComponent->GetInstanceBoneAttachmentSocketIndex(*ChildId) == INDEX_NONE)
			{
				continue;
			}

			// An entity attachment may name another parent, so its instance stays attached.
			const FInstancedSkinnedMeshComponentSharedDataKey* const EntityParentKey = ChildSharedData->EntityAttachmentParents.Find(Entity);
			if (EntityParentKey != nullptr && *EntityParentKey != ParentKey)
			{
				continue;
			}

			ChildComponent->ClearInstanceBoneAttachment(*ChildId);
			ChildSharedData->EntitiesRequiringAttachmentUpdate.Add(Entity);
		}
	}
}

void UMassVisualizationComponent::ConstructSkinnedMeshComponents()
{
	TArray<UInstancedSkinnedMeshComponent*> TransientInstancedSkinnedMeshComponents;

	UE_MT_SCOPED_WRITE_ACCESS(InstancedSkinnedMeshInfosDetector);
	for (const FSkinnedMeshInstanceVisualizationDescHandle VisualDescHandle : InstancedSkinnedMeshComponentsRequiringConstructing)
	{
		ConstructSkinnedMeshComponentsForDesc(VisualDescHandle, TransientInstancedSkinnedMeshComponents);
	}
}

bool UMassVisualizationComponent::CanConstructSkinnedMeshComponentsNow() const
{
	// RegisterComponent must run on the game thread, and the new components attach to the owner's root.
	// Component lifetime work stays out of closed AutoRTFM transactions.
	const AActor* ActorOwner = GetOwner();
	const UWorld* World = GetWorld();
	return UE::Mass::Representation::bConstructISKMComponentsOnRegistration
		&& IsInGameThread()
		&& !AutoRTFM::IsClosed()
		&& IsRegistered()
		&& ActorOwner != nullptr && ActorOwner->GetRootComponent() != nullptr
		&& World != nullptr && !World->bIsTearingDown;
}

void UMassVisualizationComponent::ConstructSkinnedMeshComponentsForDesc(const FSkinnedMeshInstanceVisualizationDescHandle VisualDescHandle
	, TArray<UInstancedSkinnedMeshComponent*>& TransientInstancedSkinnedMeshComponents)
{
	AActor* ActorOwner = GetOwner();
	check(ActorOwner);

	if (!ensureMsgf(InstancedSkinnedMeshInfos.IsValidIndex(VisualDescHandle.ToIndex())
		, TEXT("InstancedSkinnedMeshInfos (size: %d) is never expected to shrink, so VisualDescHandle (value: %u) being invalid indicates it was wrong from the start.")
		, InstancedSkinnedMeshInfos.Num(), VisualDescHandle.ToIndex()))
	{
		return;
	}

	FMassInstancedSkinnedMeshInfo& Info = InstancedSkinnedMeshInfos[VisualDescHandle.ToIndex()];

	// Check if it is already created
	if (!Info.InstancedSkinnedMeshComponents.IsEmpty())
	{
		return;
	}

	// Check if there are any specified meshes for this visual type
	if (Info.Desc.Meshes.Num() == 0)
	{
		UE_LOGF(LogMassRepresentation, Error, "No associated meshes for this instanced static mesh type");
		return;
	}

	TransientInstancedSkinnedMeshComponents.Reset();
	for (const FMassSkinnedMeshInstanceVisualizationMeshDesc& InstancedSkinnedMeshDesc : Info.Desc.Meshes)
	{
		// MeshDescToInstancedSkinnedMeshComponentMap here lets us figure out whether for the given InstancedSkinnedMeshDesc we need to create a new Instanced Mesh component
		// or a one has already been created in the past. Note that we only need this intermediate map for 
		// FMassSkinnedMeshInstanceVisualizationMeshDesc that has been added to the system without specifying an
		// ISM component to handle the instances (i.e. added via FindOrAddVisualDesc rather than AddVisualDescWithISMComponents).
		// This is the only kind of FMassSkinnedMeshInstanceVisualizationMeshDesc were processing here. 
		FInstancedSkinnedMeshComponentSharedDataKey& InstancedSkinnedMeshComponentKey = MeshDescToInstancedSkinnedMeshComponentMap.FindChecked(GetTypeHash(InstancedSkinnedMeshDesc));
		FMassInstancedSkinnedMeshComponentSharedData* SharedData = InstancedSkinnedMeshComponentSharedData.Find(InstancedSkinnedMeshComponentKey);
		UInstancedSkinnedMeshComponent* InstancedSkinnedMeshComponent = SharedData ? SharedData->GetMutableInstancedSkinnedMeshComponent() : nullptr;

		if (InstancedSkinnedMeshComponent == nullptr)
		{
			InstancedSkinnedMeshComponent = NewObject<UInstancedSkinnedMeshComponent>(ActorOwner, InstancedSkinnedMeshDesc.InstancedSkinnedMeshComponentClass);
			CA_ASSUME(InstancedSkinnedMeshComponent);
			REDIRECT_OBJECT_TO_VLOG(InstancedSkinnedMeshComponent, this);

			// note that InstancedSkinnedMeshComponentKey is a reference, so the assignment below actually sets a value in MeshDescToInstancedSkinnedMeshComponentMap
			// and all subsequent handling of a given InstancedSkinnedMeshDesc configuration (i.e. containing same values) will 
			// result in referring to the InstancedSkinnedMeshComponent we just created.
			InstancedSkinnedMeshComponentKey = InstancedSkinnedMeshComponent;

			InstancedSkinnedMeshComponent->SetSkinnedAssetAndUpdate(InstancedSkinnedMeshDesc.Asset);
			for (int32 ElementIndex = 0; ElementIndex < InstancedSkinnedMeshDesc.MaterialOverrides.Num(); ++ElementIndex)
			{
				if (UMaterialInterface* MaterialOverride = InstancedSkinnedMeshDesc.MaterialOverrides[ElementIndex])
				{
					InstancedSkinnedMeshComponent->SetMaterial(ElementIndex, MaterialOverride);
				}
			}

			if (UAnimSequenceTransformProviderData* ASTPD = Cast<UAnimSequenceTransformProviderData>(InstancedSkinnedMeshDesc.TransformProvider))
			{
				// The component is still created without an instance, so the mesh renders unanimated rather than disappearing.
				UAnimSequenceTransformProviderDataInstance* ProviderInstance = ASTPD->CreateInstance(InstancedSkinnedMeshComponent);
				UE_CLOGF(ProviderInstance == nullptr, LogMassRepresentation, Warning,
					"Transform provider '%ls' created no instance for skinned mesh '%ls'; it renders unanimated.",
					*ASTPD->GetName(), *GetNameSafe(InstancedSkinnedMeshDesc.Asset));
				InstancedSkinnedMeshComponent->SetTransformProvider(ProviderInstance);
			}
			else
			{
				InstancedSkinnedMeshComponent->SetTransformProvider(InstancedSkinnedMeshDesc.TransformProvider);
			}

			InstancedSkinnedMeshComponent->SetCullDistances(0, 1000000); // @todo: Need to figure out what to do here, either LOD or cull distances.
			InstancedSkinnedMeshComponent->SetAnimationMinScreenSize(InstancedSkinnedMeshDesc.AnimationMinScreenSize);

			// Before RegisterComponent, so the first render state creation already has the floor.
			UE::Mass::Representation::ApplyISKMMinimumAllowedLOD(
				*InstancedSkinnedMeshComponent, InstancedSkinnedMeshDesc.GetAppliedMinimumAllowedLOD());

			InstancedSkinnedMeshComponent->SetupAttachment(ActorOwner->GetRootComponent());
			InstancedSkinnedMeshComponent->SetCanEverAffectNavigation(false);
			InstancedSkinnedMeshComponent->SetCollisionProfileName(UCollisionProfile::NoCollision_ProfileName);
			InstancedSkinnedMeshComponent->SetCastShadow(InstancedSkinnedMeshDesc.bCastShadows);
			InstancedSkinnedMeshComponent->Mobility = InstancedSkinnedMeshDesc.Mobility;
			InstancedSkinnedMeshComponent->SetReceivesDecals(false);
			InstancedSkinnedMeshComponent->SetHasPerInstancePrevTransforms(true);
			InstancedSkinnedMeshComponent->RegisterComponent();

			if (SharedData == nullptr)
			{
				SharedData = &InstancedSkinnedMeshComponentSharedData.Add(InstancedSkinnedMeshComponent, FMassInstancedSkinnedMeshComponentSharedData(InstancedSkinnedMeshComponent, InstancedSkinnedMeshDesc.LocalTransform));
			}
			else
			{
				SharedData->SetInstancedSkinnedMeshComponent(*InstancedSkinnedMeshComponent);
			}

			ensureMsgf(InstancedSkinnedMeshComponentMap.Find(InstancedSkinnedMeshComponent) == nullptr, TEXT("We've just created the ISMC that's being used here, so this check failing indicates hash-clash."));
			InstancedSkinnedMeshComponentMap.Add(InstancedSkinnedMeshComponent, VisualDescHandle);
		}

		TransientInstancedSkinnedMeshComponents.Add(InstancedSkinnedMeshComponent);

		check(SharedData);
		if (InstancedSkinnedMeshDesc.AttachParentMeshIndex != INDEX_NONE)
		{
			SharedData->bIsAttachmentChild = true;
		}
		else if (InstancedSkinnedMeshDesc.AttachSocketName != NAME_None)
		{
			SharedData->EntityAttachmentSocketName = InstancedSkinnedMeshDesc.AttachSocketName;
			SharedData->EntityAttachmentChildBoneName = InstancedSkinnedMeshDesc.AttachChildBoneName;
		}
		Info.AddInstancedSkinnedMeshComponent(*SharedData);
	}

	for (int32 MeshIndex = 0; MeshIndex < Info.Desc.Meshes.Num(); ++MeshIndex)
	{
		const int32 ParentMeshIndex = Info.Desc.Meshes[MeshIndex].AttachParentMeshIndex;
		if (!TransientInstancedSkinnedMeshComponents.IsValidIndex(ParentMeshIndex)
			|| !TransientInstancedSkinnedMeshComponents.IsValidIndex(MeshIndex))
		{
			continue;
		}
		const FInstancedSkinnedMeshComponentSharedDataKey ParentKey(TransientInstancedSkinnedMeshComponents[ParentMeshIndex]);
		if (FMassInstancedSkinnedMeshComponentSharedData* const ParentSharedData = InstancedSkinnedMeshComponentSharedData.Find(ParentKey))
		{
			const FInstancedSkinnedMeshComponentSharedDataKey ChildKey(TransientInstancedSkinnedMeshComponents[MeshIndex]);
			ParentSharedData->AttachmentChildKeys.AddUnique(ChildKey);
		}
	}

	// Build the LOD significance ranges
	if (TransientInstancedSkinnedMeshComponents.Num())
	{
		check(Info.LODSignificanceRanges.Num() == 0);
		BuildLODSignificanceForInstancedSkinnedMeshInfo(Info, TransientInstancedSkinnedMeshComponents);
	}
}

#if !UE_BUILD_SHIPPING
void UMassVisualizationComponent::RefreshInstancedSkinnedMeshMinimumAllowedLOD()
{
	UE_MT_SCOPED_READ_ACCESS(InstancedSkinnedMeshInfosDetector);

	int32 ChangedComponentNum = 0;
	int32 ChangedInstanceNum = 0;

	// Resolved from the descs the same way ConstructSkinnedMeshComponentsForDesc does, so no floor has to be
	// cached per component just to serve this. One component can back several descs, hence the visited set.
	TSet<UInstancedSkinnedMeshComponent*> VisitedComponents;
	for (const FMassInstancedSkinnedMeshInfo& Info : InstancedSkinnedMeshInfos)
	{
		for (const FMassSkinnedMeshInstanceVisualizationMeshDesc& MeshDesc : Info.GetDesc().Meshes)
		{
			const FInstancedSkinnedMeshComponentSharedDataKey* ComponentKey = MeshDescToInstancedSkinnedMeshComponentMap.Find(GetTypeHash(MeshDesc));
			FMassInstancedSkinnedMeshComponentSharedData* SharedData = ComponentKey ? InstancedSkinnedMeshComponentSharedData.Find(*ComponentKey) : nullptr;
			UInstancedSkinnedMeshComponent* InstancedSkinnedMeshComponent = SharedData ? SharedData->GetMutableInstancedSkinnedMeshComponent() : nullptr;
			if (InstancedSkinnedMeshComponent == nullptr || !IsValid(InstancedSkinnedMeshComponent))
			{
				continue;
			}

			bool bAlreadyVisited = false;
			VisitedComponents.Add(InstancedSkinnedMeshComponent, &bAlreadyVisited);
			if (bAlreadyVisited)
			{
				continue;
			}

			if (UE::Mass::Representation::ApplyISKMMinimumAllowedLOD(*InstancedSkinnedMeshComponent, MeshDesc.GetAppliedMinimumAllowedLOD()))
			{
				InstancedSkinnedMeshComponent->MarkRenderStateDirty();
				++ChangedComponentNum;
				ChangedInstanceNum += InstancedSkinnedMeshComponent->GetInstanceCount();
			}
		}
	}

	// Warning level: each changed component costs a scene proxy teardown and rebuild once the dirty
	// flag is serviced later in the frame.
	UE_CLOGF(ChangedComponentNum > 0, LogMassRepresentation, Warning,
		"ISKM MinimumAllowedLOD refresh marked %d component(s) covering %d instance(s) for render state recreation",
		ChangedComponentNum, ChangedInstanceNum);
}
#endif // !UE_BUILD_SHIPPING

void UMassVisualizationComponent::BuildLODSignificanceForInstancedSkinnedMeshInfo(FMassInstancedSkinnedMeshInfo& Info, TConstArrayView<UInstancedSkinnedMeshComponent*> MeshRefKeys)
{
	TArray<float> AllLODSignificances;
	auto UniqueInsertOrdered = [&AllLODSignificances](const float Significance)
		{
			int i = 0;
			for (; i < AllLODSignificances.Num(); ++i)
			{
				// I did not use epsilon check here on purpose, because it will make it hard later meshes inside.
				if (Significance == AllLODSignificances[i])
				{
					return;
				}
				if (AllLODSignificances[i] > Significance)
				{
					break;
				}
			}
			AllLODSignificances.Insert(Significance, i);
		};
	for (const FMassSkinnedMeshInstanceVisualizationMeshDesc& MeshDesc : Info.Desc.Meshes)
	{
		UniqueInsertOrdered(MeshDesc.MinLODSignificance);
		UniqueInsertOrdered(MeshDesc.MaxLODSignificance);
	}

	if (AllLODSignificances.Num() > 1)
	{
		Info.LODSignificanceRanges.SetNum(AllLODSignificances.Num() - 1);
		for (int RangeIndex = 0; RangeIndex < Info.LODSignificanceRanges.Num(); ++RangeIndex)
		{
			FMassLODInstancedSkinnedMeshSignificanceRange& Range = Info.LODSignificanceRanges[RangeIndex];
			Range.MinSignificance = AllLODSignificances[RangeIndex];
			Range.MaxSignificance = AllLODSignificances[RangeIndex + 1];
			Range.InstancedSkinnedMeshSharedDataPtr = &InstancedSkinnedMeshComponentSharedData;

			for (int MeshIndex = 0; MeshIndex < Info.Desc.Meshes.Num(); ++MeshIndex)
			{
				const FMassSkinnedMeshInstanceVisualizationMeshDesc& SkinnedMeshDesc = Info.Desc.Meshes[MeshIndex];
				const bool bAddMeshInRange = (Range.MinSignificance >= SkinnedMeshDesc.MinLODSignificance && Range.MinSignificance < SkinnedMeshDesc.MaxLODSignificance);
				if (bAddMeshInRange)
				{
					checkf(MeshRefKeys.IsValidIndex(MeshIndex) && MeshRefKeys[MeshIndex]
						, TEXT("We don't expect receiving null ISMCs at this point"));
					Range.SkinnedMeshComponentRefs.Add(MeshRefKeys[MeshIndex]);
					Range.SourceDescMeshIndices.Add(MeshIndex);
				}
			}
		}
	}
}

FSkinnedMeshInstanceVisualizationDescHandle UMassVisualizationComponent::AddInstancedSkinnedMeshInfo(const FSkinnedMeshInstanceVisualizationDesc& Desc)
{
	FSkinnedMeshInstanceVisualizationDescHandle Handle;
	if (InstancedSkinnedMeshInfosFreeIndices.Num() > 0)
	{
		Handle = InstancedSkinnedMeshInfosFreeIndices.Pop(EAllowShrinking::No);
		new(&InstancedSkinnedMeshInfos[Handle.ToIndex()]) FMassInstancedSkinnedMeshInfo(Desc);
	}
	else
	{
		int32 AddedInfoIndex = InstancedSkinnedMeshInfos.Emplace(Desc);
		Handle = FSkinnedMeshInstanceVisualizationDescHandle(AddedInfoIndex);
	}

	return Handle;
}
			
void FMassLODInstancedSkinnedMeshSignificanceRange::AddBatchedTransform(const FMassEntityHandle EntityHandle, const FTransform& Transform, const FTransform& PrevTransform, TConstArrayView<FInstancedSkinnedMeshComponentSharedDataKey> ExcludeMeshRefs)
{
	check(InstancedSkinnedMeshSharedDataPtr);
	for (int32 MeshIndex = 0; MeshIndex < SkinnedMeshComponentRefs.Num(); ++MeshIndex)
	{
		if (ExcludeMeshRefs.Contains(SkinnedMeshComponentRefs[MeshIndex]))
		{
			continue;
		}

		if (FMassInstancedSkinnedMeshComponentSharedData* SharedData = InstancedSkinnedMeshSharedDataPtr->GetAndMarkDirty(SkinnedMeshComponentRefs[MeshIndex]))
		{
			SharedData->EntitiesRequiringUpdate.Add(EntityHandle);

			// Bone-attached children have their transform driven by the attachment socket,
			// so skip the LocalTransform multiply. A valid transform is still needed for
			// AddInstance, and a child waiting on its parent renders at it until it attaches.
			if (SharedData->IsAttachmentChild())
			{
				SharedData->MeshInstanceTransforms.Add(Transform);
				SharedData->MeshInstancePrevTransforms.Add(PrevTransform);
			}
			else
			{
				SharedData->MeshInstanceTransforms.Add(SharedData->LocalTransform * Transform);
				SharedData->MeshInstancePrevTransforms.Add(SharedData->LocalTransform * PrevTransform);
			}
		}
	}
}

void FMassLODInstancedSkinnedMeshSignificanceRange::AddBatchedAnimationData(const FMassEntityHandle EntityHandle, const FMassInstancedAnimationBatchData& AnimationData, TConstArrayView<FInstancedSkinnedMeshComponentSharedDataKey> ExcludeMeshRefs)
{
	check(InstancedSkinnedMeshSharedDataPtr);
	for (int32 MeshIndex = 0; MeshIndex < SkinnedMeshComponentRefs.Num(); ++MeshIndex)
	{
		if (ExcludeMeshRefs.Contains(SkinnedMeshComponentRefs[MeshIndex]))
		{
			continue;
		}

		if (FMassInstancedSkinnedMeshComponentSharedData* SharedData = InstancedSkinnedMeshSharedDataPtr->GetAndMarkDirty(SkinnedMeshComponentRefs[MeshIndex]))
		{
			SharedData->MeshInstanceAutoPlayData.Add(AnimationData.AutoPlayData);
			SharedData->MeshInstanceBlendSpaceLayers.Add(AnimationData.BlendSpaceLayers);
			SharedData->MeshInstanceManualLayers.Add(AnimationData.ManualLayers);
		}
	}
}

void FMassLODInstancedSkinnedMeshSignificanceRange::AddBatchedCustomDataFloats(const TArray<float>& CustomFloats, const TArray<FInstancedSkinnedMeshComponentSharedDataKey>& ExcludeMeshRefs)
{
	check(InstancedSkinnedMeshSharedDataPtr);
	for (int32 MeshIndex = 0; MeshIndex < SkinnedMeshComponentRefs.Num(); ++MeshIndex)
	{
		if (ExcludeMeshRefs.Contains(SkinnedMeshComponentRefs[MeshIndex]))
		{
			continue;
		}

		if (FMassInstancedSkinnedMeshComponentSharedData* SharedData = InstancedSkinnedMeshSharedDataPtr->GetAndMarkDirty(SkinnedMeshComponentRefs[MeshIndex]))
		{
			SharedData->MeshInstanceCustomFloats.Append(CustomFloats);
		}
	}
}

void FMassLODInstancedSkinnedMeshSignificanceRange::AddBatchedCustomDataFloats(TConstArrayView<TArray<float>> PerMeshFloats, const TArray<FInstancedSkinnedMeshComponentSharedDataKey>& ExcludeMeshRefs)
{
	check(InstancedSkinnedMeshSharedDataPtr);
	check(SourceDescMeshIndices.Num() == SkinnedMeshComponentRefs.Num());

	for (int32 RangeMeshIndex = 0; RangeMeshIndex < SkinnedMeshComponentRefs.Num(); ++RangeMeshIndex)
	{
		const FInstancedSkinnedMeshComponentSharedDataKey& MeshKey = SkinnedMeshComponentRefs[RangeMeshIndex];
		if (ExcludeMeshRefs.Contains(MeshKey))
		{
			continue;
		}

		const int32 SourceIdx = SourceDescMeshIndices[RangeMeshIndex];
		if (!PerMeshFloats.IsValidIndex(SourceIdx) || PerMeshFloats[SourceIdx].IsEmpty())
		{
			continue;
		}

		if (FMassInstancedSkinnedMeshComponentSharedData* SharedData = InstancedSkinnedMeshSharedDataPtr->GetAndMarkDirty(MeshKey))
		{
			SharedData->MeshInstanceCustomFloats.Append(PerMeshFloats[SourceIdx]);
		}
	}
}

void FMassLODInstancedSkinnedMeshSignificanceRange::AddInstance(const FMassEntityHandle EntityHandle, const FTransform& Transform)
{
	check(InstancedSkinnedMeshSharedDataPtr);
	for (int32 MeshIndex = 0; MeshIndex < SkinnedMeshComponentRefs.Num(); ++MeshIndex)
	{
		if (FMassInstancedSkinnedMeshComponentSharedData* SharedData = InstancedSkinnedMeshSharedDataPtr->GetAndMarkDirty(SkinnedMeshComponentRefs[MeshIndex]))
		{
			SharedData->EntitiesRequiringUpdate.Add(EntityHandle);

			FTransform AdjustedTransform{ SharedData->LocalTransform * Transform };

			SharedData->MeshInstanceTransforms.Add(AdjustedTransform);
			SharedData->MeshInstancePrevTransforms.Add(AdjustedTransform);
		}
	}
}

void FMassLODInstancedSkinnedMeshSignificanceRange::RemoveInstance(const FMassEntityHandle EntityHandle)
{
	check(InstancedSkinnedMeshSharedDataPtr);
	for (int32 MeshIndex = 0; MeshIndex < SkinnedMeshComponentRefs.Num(); ++MeshIndex)
	{
		if (FMassInstancedSkinnedMeshComponentSharedData* SharedData = InstancedSkinnedMeshSharedDataPtr->GetAndMarkDirty(SkinnedMeshComponentRefs[MeshIndex]))
		{
			SharedData->EntitiesRequiringRemoval.Add(EntityHandle);
		}
	}
}

void FMassLODInstancedSkinnedMeshSignificanceRange::WriteCustomDataFloatsAtStartIndex(int32 MeshIndex, const TArrayView<float>& CustomFloats, const int32 FloatsPerInstance, const int32 StartFloatIndex, const TArray<FInstancedSkinnedMeshComponentSharedDataKey>& ExcludeMeshRefs)
{
	check(InstancedSkinnedMeshSharedDataPtr);
	if (SkinnedMeshComponentRefs.IsValidIndex(MeshIndex))
	{
		if (ExcludeMeshRefs.Contains(SkinnedMeshComponentRefs[MeshIndex]))
		{
			return;
		}

		if (FMassInstancedSkinnedMeshComponentSharedData* SharedData = InstancedSkinnedMeshSharedDataPtr->GetAndMarkDirty(SkinnedMeshComponentRefs[MeshIndex]))
		{
			const int32 StartIndex = FloatsPerInstance * SharedData->WriteIterator + StartFloatIndex;

			ensure(SharedData->MeshInstanceCustomFloats.Num() >= StartIndex + CustomFloats.Num());

			for (int CustomFloatIdx = 0; CustomFloatIdx < CustomFloats.Num(); CustomFloatIdx++)
			{
				SharedData->MeshInstanceCustomFloats[StartIndex + CustomFloatIdx] = CustomFloats[CustomFloatIdx];
			}
			SharedData->WriteIterator++;
		}
	}
}
