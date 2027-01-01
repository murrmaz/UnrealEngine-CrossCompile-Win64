// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "ChaosClothAsset/ClothComponent.h"
#include "ChaosClothAsset/ClothAsset.h"
#include "ChaosClothAsset/ClothAssetInteractor.h"
#include "ChaosClothAsset/ClothAssetPrivate.h"
#include "ChaosClothAsset/ClothComponentInstanceData.h"
#include "ChaosClothAsset/ClothSimulationModel.h"
#include "ChaosClothAsset/ClothSimulationProxy.h"
#include "Chaos/CollectionPropertyFacade.h"
#include "GeometryCollection/ManagedArrayCollection.h"
#include "PSOPrecache.h"
#include "Rendering/SkeletalMeshRenderData.h"
#include "SkeletalRenderPublic.h"
#include "PhysicsEngine/PhysicsAsset.h"
#include "Stats/Stats.h"

#if WITH_EDITOR
#include "Rendering/SkeletalMeshModel.h"
#endif

#include UE_INLINE_GENERATED_CPP_BY_NAME(ClothComponent)

CSV_DECLARE_CATEGORY_MODULE_EXTERN(ENGINE_API, Animation);

void FChaosClothSimulationProperties::Initialize(const TArray<TSharedRef<const FManagedArrayCollection>>& AssetCollections)
{
	FChaosDeformableSimulationPropertiesBase::Initialize(AssetCollections);
	if (!ClothOutfitInteractor)  // No need to recreate the interactor, it only needs new property facades
	{
		ClothOutfitInteractor = NewObject<UChaosClothAssetInteractor>();
	}
	ClothOutfitInteractor->SetProperties(CollectionPropertyFacades, AssetCollectionPropertyFacades);
}

void FChaosClothSimulationProperties::UpdateProperties(const TArray<TSharedRef<const FManagedArrayCollection>>& AssetPropertyCollections)
{
	FChaosDeformableSimulationPropertiesBase::UpdateProperties(AssetPropertyCollections);
	if (ClothOutfitInteractor)
	{
		ClothOutfitInteractor->SetProperties(CollectionPropertyFacades, AssetCollectionPropertyFacades);  // Only the asset facades are new, the runtime facades were updated in place
	}
}

UChaosClothComponent::UChaosClothComponent(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
}

UChaosClothComponent::UChaosClothComponent(FVTableHelper& Helper)
	: Super(Helper)
{
}

UChaosClothComponent::~UChaosClothComponent() = default;

void UChaosClothComponent::SetAsset(UChaosClothAssetBase* InAsset)
{
	SetSkinnedAssetAndUpdate(InAsset);

#if WITH_EDITORONLY_DATA
PRAGMA_DISABLE_DEPRECATION_WARNINGS
	Asset = InAsset;
PRAGMA_ENABLE_DEPRECATION_WARNINGS
#endif
}

UChaosClothAssetBase* UChaosClothComponent::GetAsset() const
{
	return Cast<UChaosClothAssetBase>(GetSkinnedAsset());
}

void UChaosClothComponent::SetClothAsset(UChaosClothAsset* InClothAsset)
{
	SetAsset(InClothAsset);
}

UChaosClothAsset* UChaosClothComponent::GetClothAsset() const
{
	return Cast<UChaosClothAsset>(GetAsset());
}

void UChaosClothComponent::ResetConfigProperties()
{
	if (IsRegistered())
	{
		if (GetAsset())
		{
			const int32 NumClothSimulationModels = GetAsset()->GetNumSimulationModels();
			ClothSimulationProperties.SetNum(NumClothSimulationModels);  // Keeps the existing interactors, so cached references survive a config reset

			for (int32 ModelIndex = 0; ModelIndex < NumClothSimulationModels; ++ModelIndex)
			{
				FChaosClothSimulationProperties& SimulationProperties = ClothSimulationProperties[ModelIndex];

				// Outered to the component, so cached references survive an Anim Blueprint recompile
				if (!SimulationProperties.ClothOutfitInteractor)
				{
					SimulationProperties.ClothOutfitInteractor = NewObject<UChaosClothAssetInteractor>(this, NAME_None, RF_Transient | RF_TextExportTransient);
				}
				SimulationProperties.Initialize(GetAsset()->GetCollections(ModelIndex));
			}
		}
		else
		{
			ClothSimulationProperties.Reset();
		}
	}
	else
	{
		ClothSimulationProperties.Reset();
		UE_LOGF(LogChaosClothAsset, Warning, "Chaos Cloth Component [%ls]: Trying to reset runtime config properties without being registered.", *GetName());
	}
}

void UChaosClothComponent::UpdateConfigProperties()
{
	if (IsRegistered())
	{
		if (GetAsset() && GetAsset()->GetNumSimulationModels() == ClothSimulationProperties.Num())
		{
			for (int32 ModelIndex = 0; ModelIndex < ClothSimulationProperties.Num(); ++ModelIndex)
			{
				ClothSimulationProperties[ModelIndex].UpdateProperties(GetAsset()->GetCollections(ModelIndex));
			}
		}
	}
}

void UChaosClothComponent::WaitForExistingParallelClothSimulation_GameThread()
{
	WaitForExistingParallelSimulation_GameThread();
}

void UChaosClothComponent::RecreateClothSimulationProxy()
{
	RecreateSimulationProxy();
}

void UChaosClothComponent::PostLoad()
{
	Super::PostLoad();

	RefreshAsset();
}

void UChaosClothComponent::PostDuplicate(bool bDuplicateForPIE)
{
	Super::PostDuplicate(bDuplicateForPIE);

	RefreshAsset();
}

void UChaosClothComponent::RefreshAsset()
{
#if WITH_EDITORONLY_DATA
PRAGMA_DISABLE_DEPRECATION_WARNINGS
	Asset = GetAsset();
PRAGMA_ENABLE_DEPRECATION_WARNINGS
#endif
}

#if WITH_EDITOR
void UChaosClothComponent::PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent)
{
	if (const FProperty* const Property = PropertyChangedEvent.Property)
	{
PRAGMA_DISABLE_DEPRECATION_WARNINGS
		if (Property->GetFName() == GET_MEMBER_NAME_CHECKED(UChaosClothComponent, Asset))
		{
			SetAsset(Asset);  // Do not remove, ImportText_Direct skips the UPROPERTY Setter
		}
PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}

	Super::PostEditChangeProperty(PropertyChangedEvent);
}

void UChaosClothComponent::PostEditImport()
{
	Super::PostEditImport();

	// Sync the alias after a duplicate or paste (PostDuplicate is not called on actor components)
	RefreshAsset();
}

TStructOnScope<FActorComponentInstanceData> UChaosClothComponent::GetComponentInstanceData() const
{
	return MakeStructOnScope<FActorComponentInstanceData, FChaosClothComponentInstanceData>(this);
}
#endif // WITH_EDITOR

void UChaosClothComponent::InitializeSimulationProperties()
{
	ResetConfigProperties();
}

void UChaosClothComponent::ReleaseSimulationProperties()
{
	ClothSimulationProperties.Reset();
}

void UChaosClothComponent::SetSkinnedAssetAndUpdate(USkinnedAsset* InSkinnedAsset, bool bReinitPose)
{
	if (InSkinnedAsset != GetSkinnedAsset())
	{
		// Note: It is not necessary to stop the current simulation here, since it will die off once the proxy is recreated

		// Change the skinned asset, dirty render states, ...etc.
		Super::SetSkinnedAssetAndUpdate(InSkinnedAsset, bReinitPose);

		if (IsRegistered())
		{
			// Update the component bone transforms (for colliders) from the new cloth asset
			UpdateComponentSpaceTransforms();

			// Fill up the property collection with the new cloth asset properties
			ClothSimulationProperties.Reset();  // Drops the previous asset's interactors rather than rebinding them to other models
			ResetConfigProperties();

			// Hard reset the simulation
			RecreateSimulationProxy();
		}

		// Update the component visibility in case the new render mesh has no valid LOD
		UpdateVisibility();
	}
}

bool UChaosClothComponent::HasAnySimulationMeshData(int32 LODIndex) const
{
	if (const UChaosClothAssetBase* const AssetToSimulate = GetAsset())
	{
		const int32 NumSimulationModels = AssetToSimulate->GetNumSimulationModels();
		for (int32 ModelIndex = 0; ModelIndex < NumSimulationModels; ++ModelIndex)
		{
			if (const TSharedPtr<const FChaosClothSimulationModel> ClothSimulationModel = AssetToSimulate->GetClothSimulationModel(ModelIndex))
			{
				if (ClothSimulationModel->IsValidLodIndex(LODIndex)
					&& ClothSimulationModel->GetNumVertices(LODIndex) > 0)
				{
					return true;
				}
			}
		}
	}
	return false;
}

TSharedPtr<UE::Chaos::ClothAsset::FClothSimulationProxy> UChaosClothComponent::CreateClothSimulationProxy()
{
	using namespace UE::Chaos::ClothAsset;
	return MakeShared<FClothSimulationProxy>(*this);
}

void UChaosClothComponent::CreateSimulationProxy()
{
	ClothSimulationProxy = CreateClothSimulationProxy();
}

bool UChaosClothComponent::IsCompatibleLeader(const UChaosDeformableComponentBase& LeaderComponent) const
{
	return LeaderComponent.IsA<UChaosClothComponent>();
}

void UChaosClothComponent::StartNewParallelSimulation(float DeltaTime)
{
	if (ClothSimulationProxy.IsValid())
	{
		CSV_SCOPED_TIMING_STAT(Animation, Cloth);
		ClothSimulationProxy->Tick_GameThread(DeltaTime);
	}
}

void UChaosClothComponent::ClearPropertyCollectionsDirtyFlags(int32 LODIndex) const
{
	for (const FChaosClothSimulationProperties& SimulationProperties : ClothSimulationProperties)
	{
		SimulationProperties.ClearDirtyFlags(LODIndex);
	}
}

const UChaosDeformableAssetBase* UChaosClothComponent::GetDeformableAsset() const
{
	return GetAsset();
}

UChaosClothAssetInteractor* UChaosClothComponent::GetClothOutfitInteractor(int32 ModelIndex, const FName ClothSimulationModelName)
{
	check(IsInGameThread());
	const int32 Index = FindSimulationModelIndex(ModelIndex, ClothSimulationModelName, ClothSimulationProperties.Num());
	return ClothSimulationProperties.IsValidIndex(Index) ? ClothSimulationProperties[Index].ClothOutfitInteractor : nullptr;
}

void UChaosClothComponent::ResetSimulationProxy()
{
	ClothSimulationProxy.Reset();
}

void UChaosClothComponent::PreProcessSimulation(const float DeltaTime)
{
	if (ClothSimulationProxy.IsValid())
	{
		constexpr bool bForceWaitForInitialization = true;
		ClothSimulationProxy->PreProcess_GameThread(DeltaTime, bForceWaitForInitialization);
	}
}

void UChaosClothComponent::WriteToSimulation(const float DeltaTime, const bool bAsyncTask)
{
	using namespace ::Chaos::Softs;
	if (ClothSimulationProxy.IsValid())
	{
		ClothSimulationProxy->PreSimulate_GameThread(DeltaTime);
	}
}

void UChaosClothComponent::ReadFromSimulation(const float /*DeltaTime*/, const bool /*bAsyncTask*/)
{
	if (ClothSimulationProxy.IsValid())
	{
		ClothSimulationProxy->PostSimulate_GameThread();
		InvalidateCachedBounds();
	}
}

void UChaosClothComponent::PostProcessSimulation(const float /*DeltaTime*/)
{
	if (ClothSimulationProxy.IsValid())
	{
		ClothSimulationProxy->PostProcess_GameThread();
	}
}

const FReferenceSkeleton* UChaosClothComponent::GetReferenceSkeleton() const
{
	return GetAsset() ? &GetAsset()->GetRefSkeleton() : nullptr;
}

int32 UChaosClothComponent::GetSimulationGroupId(const UChaosDeformableAssetBase* InAsset, int32 ModelIndex) const
{
	const UChaosClothAssetBase* const ClothAsset = GetAsset();
	return
		ClothAsset && InAsset == ClothAsset &&
		ModelIndex >= 0 &&
		ModelIndex < ClothAsset->GetNumSimulationModels() &&
		ClothAsset->GetClothSimulationModel(ModelIndex).IsValid() ? ModelIndex : INDEX_NONE;
}

#if WITH_EDITORONLY_DATA
namespace UE::Chaos::ClothAsset::Private
{
	/** LOD state this component swaps out while a geometry cache generation is running. */
	struct FClothGeometryCacheState : public IDataflowGeometryCachable::IState
	{
		int32 ForcedLOD = 0;
	};
}
#endif

TUniquePtr<IDataflowGeometryCachable::IState> UChaosClothComponent::BeginGeometryCacheGeneration()
{
#if WITH_EDITORONLY_DATA
	using namespace UE::Chaos::ClothAsset::Private;

	// Force LOD 0 once here, not per frame: GetCPUSkinnedVertices would refresh the bones for every sample.
	constexpr int32 LODIndex = 0;
	TUniquePtr<FClothGeometryCacheState> BackupState = MakeUnique<FClothGeometryCacheState>();
	BackupState->ForcedLOD = GetForcedLOD();

	SetForcedLOD(LODIndex + 1);
	UpdateLODStatus();
	return BackupState;
#else
	return nullptr;
#endif
}

void UChaosClothComponent::EndGeometryCacheGeneration(TUniquePtr<IDataflowGeometryCachable::IState> State)
{
#if WITH_EDITORONLY_DATA
	using namespace UE::Chaos::ClothAsset::Private;

	// Safe by contract: the caller hands back exactly what BeginGeometryCacheGeneration returned.
	const FClothGeometryCacheState* const BackupState = static_cast<const FClothGeometryCacheState*>(State.Get());
	if (!BackupState)
	{
		return;
	}

	SetForcedLOD(BackupState->ForcedLOD);
	GeometryCachePositions.Empty();
#endif
}

void UChaosClothComponent::AdvanceGeometryCacheFrame()
{
#if WITH_EDITORONLY_DATA
	TArray<FFinalSkinVertex> FinalVertices;
	GetCPUSkinnedCachedFinalVertices(FinalVertices);

	GeometryCachePositions.Reset(FinalVertices.Num());
	for (const FFinalSkinVertex& FinalVertex : FinalVertices)
	{
		GeometryCachePositions.Emplace(FinalVertex.Position);
	}
#endif
}

TArray<FVector3f> UChaosClothComponent::GetGeometryCachePositions() const
{
#if WITH_EDITORONLY_DATA
	return GeometryCachePositions;
#else
	return TArray<FVector3f>();
#endif
}

const USkinnedAsset* UChaosClothComponent::GetGeometryCacheSkinnedAsset() const
{
	return GetAsset();
}

TOptional<TArray<int32>> UChaosClothComponent::GetMeshImportVertexMap(const USkinnedAsset& SkinnedMeshAsset) const
{
#if WITH_EDITORONLY_DATA
	constexpr int32 LODIndex = 0;
	if (const FSkeletalMeshModel* const ImportedModel = SkinnedMeshAsset.GetImportedModel())
	{
		if (ImportedModel->LODModels.IsValidIndex(LODIndex))
		{
			return ImportedModel->LODModels[LODIndex].MeshToImportVertexMap;
		}
	}
#endif
	return TOptional<TArray<int32>>();
}

UE::Chaos::Deformable::FDeformableSimulationProxyBase* UChaosClothComponent::GetSimulationProxy()
{
	return ClothSimulationProxy.Get();
}

const UE::Chaos::Deformable::FDeformableSimulationProxyBase* UChaosClothComponent::GetSimulationProxy() const
{
	return ClothSimulationProxy.Get();
}
