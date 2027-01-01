// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "ChaosDeformable/DeformableComponent.h"
#include "ChaosDeformable/DeformableAsset.h"
#include "ChaosDeformable/DeformableAssetInteractor.h"
#include "ChaosDeformable/DeformableAssetPrivate.h"
#include "ChaosDeformableBase/CollisionSources.h"
#include "ChaosDeformableBase/DeformableSimulationModelBase.h"
#include "ChaosDeformable/DeformableSimulationProxy.h"
#include "ChaosUnifiedDeformableSolver/DeformableEmbeddedBindingsFacade.h"
#include "ChaosFlesh/FleshCollectionEngineUtility.h" // for ChaosFlesh::GetMeshId
#include "Chaos/CollectionPropertyFacade.h"
#include "GeometryCollection/GeometryCollection.h"
#include "GeometryCollection/Facades/CollectionTetrahedralBindingsFacade.h"
#include "Components/SkeletalMeshComponent.h"
#include "GeometryCollection/ManagedArrayCollection.h"
#include "Stats/Stats.h"

#if WITH_EDITOR
#include "Rendering/SkeletalMeshModel.h"
#endif

#include UE_INLINE_GENERATED_CPP_BY_NAME(DeformableComponent)

CSV_DECLARE_CATEGORY_MODULE_EXTERN(ENGINE_API, Animation);

void FChaosDeformableSimulationProperties::Initialize(const TArray<TSharedRef<const FManagedArrayCollection>>& AssetPropertyCollections)
{
	FChaosDeformableSimulationPropertiesBase::Initialize(AssetPropertyCollections);
	if (!DeformableInteractor)  // No need to recreate the interactor, it only needs new property facades
	{
		DeformableInteractor = NewObject<UDeformableAssetInteractor>();
	}
	DeformableInteractor->SetProperties(CollectionPropertyFacades, AssetCollectionPropertyFacades);
}

void FChaosDeformableSimulationProperties::UpdateProperties(const TArray<TSharedRef<const FManagedArrayCollection>>& AssetPropertyCollections)
{
	FChaosDeformableSimulationPropertiesBase::UpdateProperties(AssetPropertyCollections);
	if (DeformableInteractor)
	{
		DeformableInteractor->SetProperties(CollectionPropertyFacades, AssetCollectionPropertyFacades);  // Only the asset facades are new, the runtime facades were updated in place
	}
}

UDeformableComponent::UDeformableComponent(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
}

UDeformableComponent::UDeformableComponent(FVTableHelper& Helper)
	: Super(Helper)
{
}

UDeformableComponent::~UDeformableComponent() = default;

void UDeformableComponent::SetAsset(UDeformableAsset* InAsset)
{
	SetSkinnedAssetAndUpdate(InAsset);

#if WITH_EDITORONLY_DATA
	PRAGMA_DISABLE_DEPRECATION_WARNINGS
		Asset = InAsset;
	PRAGMA_ENABLE_DEPRECATION_WARNINGS
#endif
}

UDeformableAsset* UDeformableComponent::GetAsset() const
{
	return Cast<UDeformableAsset>(GetSkinnedAsset());
}

void UDeformableComponent::ResetConfigProperties()
{
	if (IsRegistered())
	{
		if (GetAsset())
		{
			const int32 NumDeformableSimulationModels = GetAsset()->GetNumSimulationModels();
			DeformableSimulationProperties.SetNum(NumDeformableSimulationModels);  // Keeps the existing interactors, so cached references survive a config reset

			for (int32 ModelIndex = 0; ModelIndex < NumDeformableSimulationModels; ++ModelIndex)
			{
				FChaosDeformableSimulationProperties& SimulationProperties = DeformableSimulationProperties[ModelIndex];

				// Outered to the component, so cached references survive an Anim Blueprint recompile
				if (!SimulationProperties.DeformableInteractor)
				{
					SimulationProperties.DeformableInteractor = NewObject<UDeformableAssetInteractor>(this, NAME_None, RF_Transient | RF_TextExportTransient);
				}
				SimulationProperties.Initialize(GetAsset()->GetCollections(ModelIndex));
			}

			if (!DeformableSolverProperties.DeformableInteractor)
			{
				DeformableSolverProperties.DeformableInteractor = NewObject<UDeformableAssetInteractor>(this, NAME_None, RF_Transient | RF_TextExportTransient);
			}
			DeformableSolverProperties.Initialize(GetAsset()->GetSolverPropertyCollections());
		}
		else
		{
			ReleaseSimulationProperties();
		}
	}
	else
	{
		ReleaseSimulationProperties();
		UE_LOGF(LogChaosDeformableAsset, Warning, "Chaos Deformable Component [%ls]: Trying to reset runtime config properties without being registered.", *GetName());
	}
}

void UDeformableComponent::UpdateConfigProperties()
{
	if (IsRegistered())
	{
		if (GetAsset() && GetAsset()->GetNumSimulationModels() == DeformableSimulationProperties.Num())
		{
			for (int32 ModelIndex = 0; ModelIndex < DeformableSimulationProperties.Num(); ++ModelIndex)
			{
				DeformableSimulationProperties[ModelIndex].UpdateProperties(GetAsset()->GetCollections(ModelIndex));
			}
			DeformableSolverProperties.UpdateProperties(GetAsset()->GetSolverPropertyCollections());
			// The proxy's configs deep-copied the collections; mark them dirty so a running sim re-copies the new values
			if (DeformableSimulationProxy.IsValid())
			{
				DeformableSimulationProxy->MarkConfigsDirty();
			}
		}
	}
}

void UDeformableComponent::PostLoad()
{
	Super::PostLoad();

	RefreshAsset();
}

void UDeformableComponent::PostDuplicate(bool bDuplicateForPIE)
{
	Super::PostDuplicate(bDuplicateForPIE);

	RefreshAsset();
}

void UDeformableComponent::RefreshAsset()
{
#if WITH_EDITORONLY_DATA
PRAGMA_DISABLE_DEPRECATION_WARNINGS
	Asset = GetAsset();
PRAGMA_ENABLE_DEPRECATION_WARNINGS
#endif
}

#if WITH_EDITOR
void UDeformableComponent::PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent)
{
	// Set the skinned asset pointer with the alias pointer (must happen before the call to Super::PostEditChangeProperty)
	if (const FProperty* const Property = PropertyChangedEvent.Property)
	{
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
			if (Property->GetFName() == GET_MEMBER_NAME_CHECKED(UDeformableComponent, Asset))
			{
				SetAsset(Asset);
			}
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}

	if (DeformableSimulationProxy.IsValid())
	{
		DeformableSimulationProxy->MarkConfigsDirty();
	}

	Super::PostEditChangeProperty(PropertyChangedEvent);
}

void UDeformableComponent::PostEditImport()
{
	Super::PostEditImport();

	// Sync the alias after a duplicate or paste (PostDuplicate is not called on actor components)
	RefreshAsset();
}
#endif // WITH_EDITOR

void UDeformableComponent::InitializeSimulationProperties()
{
	ResetConfigProperties();
}

void UDeformableComponent::ReleaseSimulationProperties()
{
	DeformableSimulationProperties.Reset();
	DeformableSolverProperties = FChaosDeformableSimulationProperties();
}

void UDeformableComponent::SetSkinnedAssetAndUpdate(USkinnedAsset* InSkinnedAsset, bool bReinitPose)
{
	if (InSkinnedAsset != GetSkinnedAsset())
	{
		// Note: It is not necessary to stop the current simulation here, since it will die off once the proxy is recreated

		// Change the skinned asset, dirty render states, ...etc.
		Super::SetSkinnedAssetAndUpdate(InSkinnedAsset, bReinitPose);

		if (IsRegistered())
		{
			// Update the component bone transforms (for colliders) from the new deformable asset
			UpdateComponentSpaceTransforms();

			// Fill up the property collection with the new deformable asset properties
			ReleaseSimulationProperties();  // Drops the previous asset's interactors rather than rebinding them to other models
			ResetConfigProperties();

			// Hard reset the simulation
			RecreateSimulationProxy();
		}

		// Update the component visibility in case the new render mesh has no valid LOD
		UpdateVisibility();
	}
}

TSharedPtr<UE::Chaos::Deformable::FDeformableSimulationProxy> UDeformableComponent::CreateDeformableSimulationProxy()
{
	using namespace UE::Chaos::Deformable;
	return MakeShared<FDeformableSimulationProxy>(*this);
}

void UDeformableComponent::CreateSimulationProxy()
{
	DeformableSimulationProxy = CreateDeformableSimulationProxy();
}

bool UDeformableComponent::IsCompatibleLeader(const UChaosDeformableComponentBase& LeaderComponent) const
{
	return LeaderComponent.IsA<UDeformableComponent>();
}

void UDeformableComponent::AddStaticMeshCollisionSource(UStaticMeshComponent* SourceComponent)
{
	GetCollisionSources().Add(SourceComponent);
}

void UDeformableComponent::RemoveStaticMeshCollisionSource(const UStaticMeshComponent* SourceComponent)
{
	GetCollisionSources().Remove(SourceComponent);
}

void UDeformableComponent::StartNewParallelSimulation(float DeltaTime)
{
	if (!DeformableSimulationProxy.IsValid())
	{
		return;
	}
	CSV_SCOPED_TIMING_STAT(Animation, Deformable);
	// Push input via the same IDataflowPhysicsSolverInterface bridge as the dataflow path.
	WriteToSimulation(DeltaTime, false);

	if (DeformableSimulationProxy->IsSimulating(DeltaTime))
	{
		DeformableSimulationProxy->StartParallelSimulation_GameThread();
	}
}

const UChaosDeformableAssetBase* UDeformableComponent::GetDeformableAsset() const
{
	return GetAsset();
}

UDeformableAssetInteractor* UDeformableComponent::GetDeformableInteractor(int32 ModelIndex, const FName DeformableSimulationModelName)
{
	check(IsInGameThread());
	const int32 Index = FindSimulationModelIndex(ModelIndex, DeformableSimulationModelName, DeformableSimulationProperties.Num());
	return DeformableSimulationProperties.IsValidIndex(Index) ? DeformableSimulationProperties[Index].DeformableInteractor : nullptr;
}

UDeformableAssetInteractor* UDeformableComponent::GetUnifiedDeformableSolverInteractor() const
{
	check(IsInGameThread());
	return DeformableSolverProperties.DeformableInteractor;
}

int32 UDeformableComponent::GetSimulationGroupId(const UChaosDeformableAssetBase* InAsset, int32 ModelIndex) const
{
	// The component's render sections are built with CorrespondClothAssetIndex == PieceIndex (see UE::Chaos::DeformableAssetBase::MergeSourceAsset).
	return (InAsset && InAsset == GetAsset()) ? ModelIndex : INDEX_NONE;
}

const FReferenceSkeleton* UDeformableComponent::GetReferenceSkeleton() const
{
	return GetAsset() ? &GetAsset()->GetRefSkeleton() : nullptr;
}

const TArray<TSharedPtr<const FManagedArrayCollection>>& UDeformableComponent::GetPropertyCollections(const UChaosDeformableAssetBase* InAsset, int32 ModelIndex) const
{
	if (InAsset == GetAsset() && DeformableSimulationProperties.IsValidIndex(ModelIndex))
	{
		return DeformableSimulationProperties[ModelIndex].PropertyCollections;
	}
	static const TArray<TSharedPtr<const FManagedArrayCollection>> EmptyManagedArrayCollectionArray;
	return EmptyManagedArrayCollectionArray;
}

bool UDeformableComponent::HasAnySimulationMeshData(int32 LodIndex) const
{
	const UDeformableAsset* const DeformableAsset = GetAsset();
	return DeformableAsset && DeformableAsset->HasAnySimulationMeshData(LodIndex);
}

void UDeformableComponent::ClearPropertyCollectionsDirtyFlags(int32 LodIndex) const
{
	for (const FChaosDeformableSimulationProperties& Properties : DeformableSimulationProperties)
	{
		Properties.ClearDirtyFlags(LodIndex);
	}
	DeformableSolverProperties.ClearDirtyFlags(LodIndex);
}

TArray<TPair<FName, float>> UDeformableComponent::GetAnimationCurveValues() const
{
	TArray<TPair<FName, float>> CurveValues;
#if WITH_EDITOR // GetAnimationCurves() (the lockstep curve buffer) is editor-only, matching the flesh curve-override path.
	// Mirror ChaosFlesh: harvest curves from every skeletal mesh component on the owner actor, not just the leader pose component.
	TArray<const USkeletalMeshComponent*> CurveSourceComponents;
	if (const AActor* const Owner = GetOwner())
	{
		TArray<USkeletalMeshComponent*> OwnerComponents;
		Owner->GetComponents<USkeletalMeshComponent>(OwnerComponents);
		CurveSourceComponents.Reserve(OwnerComponents.Num() + 1);
		for (const USkeletalMeshComponent* const OwnerSkeletalMeshComponent : OwnerComponents)
		{
			CurveSourceComponents.Add(OwnerSkeletalMeshComponent);
		}
	}
	if (const USkeletalMeshComponent* const LeaderComponent = Cast<USkeletalMeshComponent>(LeaderPoseComponent.Get()))
	{
		CurveSourceComponents.AddUnique(LeaderComponent);
	}
	for (const USkeletalMeshComponent* const CurveSourceComponent : CurveSourceComponents)
	{
		// Read-side curve buffer, kept in lockstep with GetComponentSpaceTransforms (matches the flesh curve-override path).
		const FBlendedHeapCurve& AnimCurves = CurveSourceComponent->GetAnimationCurves();
		CurveValues.Reserve(CurveValues.Num() + AnimCurves.Num());
		AnimCurves.ForEachElement(
			[&CurveValues](const UE::Anim::FCurveElement& CurveElement)
			{
				CurveValues.Emplace(CurveElement.Name, CurveElement.Value);
			});
	}
#endif // WITH_EDITOR
	return CurveValues;
}

void UDeformableComponent::ResetSimulationProxy()
{
	DeformableSimulationProxy.Reset();
}

void UDeformableComponent::WriteToSimulation(const float DeltaTime, const bool bAsyncTask)
{
	if (!DeformableSimulationProxy.IsValid())
	{
		return;
	}

	if (bAsyncTask)
	{
		// Dataflow Editor's async caching task drives this from a worker thread.
		DeformableSimulationProxy->PushFixedTimeStepInputs_AnyThread(DeltaTime);
		return;
	}

	DeformableSimulationProxy->PreProcess_GameThread(DeltaTime);
	DeformableSimulationProxy->PreSimulate_GameThread(DeltaTime);
}

void UDeformableComponent::ReadFromSimulation(const float DeltaTime, const bool bAsyncTask)
{
	if (!DeformableSimulationProxy.IsValid())
	{
		return;
	}

	if (bAsyncTask)
	{
		// Cache adapter reads solver state directly via PhysicsThreadAccess;
		// CurrentSimulationData is for skeletal rendering and is inactive
		// during the editor's cache bake.
		return;
	}

	DeformableSimulationProxy->PostSimulate_GameThread();
	InvalidateCachedBounds();
}

UE::Chaos::Deformable::FDeformableSimulationProxyBase* UDeformableComponent::GetSimulationProxy()
{
	return DeformableSimulationProxy.Get();
}

const UE::Chaos::Deformable::FDeformableSimulationProxyBase* UDeformableComponent::GetSimulationProxy() const
{
	return DeformableSimulationProxy.Get();
}


DEFINE_LOG_CATEGORY_STATIC(LogDeformableGeometryCache, Log, All);

namespace
{
	// Evaluate the embed bindings for MeshId against the target soft body's current sim positions (empty if no bindings exist).
	// Bindings are resolved from ExternalBindings alone (the geometry-cache node path).
	static TArray<FVector3f> ComputeDeformableCachePositions(const UDeformableComponent& Component, const FString& MeshId, const FManagedArrayCollection& ExternalBindings)
	{
		using namespace UE::Chaos::Deformable;
		TArray<FVector3f> OutPositions;

		UDeformableAsset* Asset = Cast<UDeformableAsset>(Component.GetAsset());
		const UE::Chaos::Deformable::FDeformableSimulationProxy* Proxy = Component.GetDeformableSimulationProxy();
		if (!Asset || !Proxy)
		{
			return OutPositions;
		}
		const TArray<FChaosDeformablePiece>& Pieces = Asset->GetPieces();
		const TMap<int32, FClothSimulData>& SimData = Proxy->GetCurrentSimulationData_AnyThread();

		// Resolve bindings from the node-provided ExternalBindings embed table.
		const FManagedArrayCollection* BindingsCollection = nullptr;
		FName BindingMeshIdName;
		int32 TetIndex = INDEX_NONE;
		int32 EffectiveLOD = 0;
		int32 TargetPieceIndex = INDEX_NONE;

		const FManagedArrayCollection& EmbedSource = ExternalBindings;
		FDeformableEmbeddedBindingsFacade EmbedFacade(EmbedSource);
		if (EmbedFacade.IsValid())
		{
			for (int32 EmbedIdx = 0; EmbedIdx < EmbedFacade.NumEmbeddings(); ++EmbedIdx)
			{
				FGuid EntryGuid;
				FString EntryMeshId;
				int32 EntryLOD = 0;
				EmbedFacade.GetEmbedding(EmbedIdx, EntryGuid, EntryMeshId, EntryLOD);
				if (EntryMeshId != MeshId)
				{
					continue;
				}
				const int32 PieceIdx = Pieces.IndexOfByPredicate([&EntryGuid](const FChaosDeformablePiece& P) { return P.AssetGuid == EntryGuid; });
				if (PieceIdx == INDEX_NONE)
				{
					continue;
				}
				const FName Combined = FDeformableEmbeddedBindingsFacade::MakeBindingMeshId(EntryGuid, MeshId);
				const int32 Idx = GeometryCollection::Facades::FTetrahedralBindings(EmbedSource).GetTetMeshIndex(Combined, EntryLOD);
				if (Idx != INDEX_NONE)
				{
					BindingsCollection = &EmbedSource;
					BindingMeshIdName = Combined;
					TetIndex = Idx;
					EffectiveLOD = EntryLOD;
					TargetPieceIndex = PieceIdx;
					break;
				}
			}
		}

		if (!BindingsCollection || !Pieces.IsValidIndex(TargetPieceIndex) || Pieces[TargetPieceIndex].Collections.Num() == 0)
		{
			// Mesh isn't embedded into any soft body of this deformable (e.g. a mesh bound against an asset that isn't part of
			// this deformable, or a different mesh than the one embedded). Nothing to deform.
			UE_LOGF(LogDeformableGeometryCache, Warning, "ComputeGeometryCachePositions - No embed bindings found for mesh '%ls' in deformable '%ls'.", *MeshId, *Component.GetName());
			return OutPositions;
		}

		const FChaosDeformablePiece& TargetPiece = Pieces[TargetPieceIndex];
		const TSharedRef<const FManagedArrayCollection>& TargetColl = TargetPiece.Collections[0];
		const TManagedArray<FVector3f>* RestVertices = (TargetPiece.Type == EChaosDeformablePieceAssetType::Cloth)
			? TargetColl->FindAttribute<FVector3f>("SimPosition3D", "SimVertices3D")
			: TargetColl->FindAttribute<FVector3f>("Vertex", FGeometryCollection::VerticesGroup);
		if (!RestVertices)
		{
			return OutPositions;
		}

		// Current sim positions for the target soft body (one entry per sim particle = bindings parent space).
		const FClothSimulData* PieceSim = SimData.Find(TargetPieceIndex);
		if (!PieceSim)
		{
			return OutPositions;
		}
		// FClothSimulData positions are in reference space (see FDeformableSimulationProxy::WriteSimulationData); bring them
		// into the component/collection space the rest vertices and bindings were authored in (matches the render path's Transform).
		if (PieceSim->Positions.Num() != RestVertices->Num())
		{
			UE_LOGF(LogDeformableGeometryCache, Warning, "ComputeGeometryCachePositions - Sim position count (%d) does not match rest vertex count (%d) for mesh '%ls'.", PieceSim->Positions.Num(), RestVertices->Num(), *MeshId);
			return OutPositions;
		}
		const FTransform RefToComponent = PieceSim->ComponentRelativeTransform;
		TArray<::Chaos::TVector<::Chaos::FRealSingle, 3>> CurrVertices;
		CurrVertices.SetNumUninitialized(PieceSim->Positions.Num());
		for (int32 i = 0; i < PieceSim->Positions.Num(); ++i)
		{
			const FVector3f P = (FVector3f)RefToComponent.TransformPosition((FVector)PieceSim->Positions[i]);
			CurrVertices[i] = ::Chaos::TVector<::Chaos::FRealSingle, 3>(P.X, P.Y, P.Z);
		}

		GeometryCollection::Facades::FTetrahedralBindings TetBindings(*BindingsCollection);
		if (!TetBindings.ReadBindingsGroup(TetIndex, BindingMeshIdName, EffectiveLOD))
		{
			return OutPositions;
		}
		TUniquePtr<GeometryCollection::Facades::FTetrahedralBindings::Evaluator> Eval = TetBindings.InitEvaluator(RestVertices);
		if (!Eval || !Eval->IsValid())
		{
			return OutPositions;
		}

		const int32 NumVerts = Eval->NumVertices();
		OutPositions.SetNumUninitialized(NumVerts);
		for (int32 j = 0; j < NumVerts; ++j)
		{
			OutPositions[j] = Eval->GetEmbeddedPosition(j, CurrVertices);
		}
		return OutPositions;
	}
}

TArray<FVector3f> UDeformableComponent::ComputeGeometryCachePositions(const UDeformableComponent& Component, const FString& MeshId, const FManagedArrayCollection& ExternalBindings)
{
	return ComputeDeformableCachePositions(Component, MeshId, ExternalBindings);
}

TOptional<TArray<int32>> UDeformableComponent::GetMeshImportVertexMap(const USkinnedAsset& SkinnedMeshAsset) const
{
	constexpr int32 LODIndex = 0;
	const TOptional<TArray<int32>> None;
#if WITH_EDITORONLY_DATA  // Like UChaosClothComponent::GetMeshImportVertexMap, the imported model is editor only data
	const FSkeletalMeshModel* const Model = SkinnedMeshAsset.GetImportedModel();
	if (!Model || !Model->LODModels.IsValidIndex(LODIndex))
	{
		return None;
	}
	const TArray<int32>& Map = Model->LODModels[LODIndex].MeshToImportVertexMap;
	if (Map.IsEmpty())
	{
		return None;
	}
	return Map;
#else
	return None;
#endif
}