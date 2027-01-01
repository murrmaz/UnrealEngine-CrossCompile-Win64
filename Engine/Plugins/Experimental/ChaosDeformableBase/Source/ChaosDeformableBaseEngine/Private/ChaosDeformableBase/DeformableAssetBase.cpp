// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "ChaosDeformableBase/DeformableAssetBase.h"
#include "Animation/ReferenceSkeletonModifier.h"
#include "ChaosDeformableBase/DeformableComponentBase.h"
#include "ChaosDeformableBase/DeformableRenderDataMerge.h"
#include "ChaosDeformableBase/DeformableSimulationModelBase.h"
#include "ChaosDeformableBase/DeformableSKMClothingAssetBase.h"
#include "ClothingSimulationFactory.h"
#include "ClothingSimulationInstance.h"
#include "ClothingSimulationInteractor.h"
#include "ComponentReregisterContext.h"
#include "Components/SkeletalMeshComponent.h"
#include "Components/SkinnedMeshComponent.h"
#include "Containers/Set.h"
#include "Modules/ModuleManager.h"
#include "Engine/SkeletalMesh.h"
#include "Engine/SkinnedAssetAsyncCompileUtils.h"
#include "SkeletalMeshEngineData.h"
#include "SkinnedMeshComponentScopes.h"
#include "UObject/UObjectIterator.h"
#if WITH_EDITOR
#include "CoreGlobals.h"
#include "Engine/RendererSettings.h"
#include "Interfaces/ITargetPlatform.h"
#include "Interfaces/ITargetPlatformManagerModule.h"
#include "ProfilingDebugging/CpuProfilerTrace.h"
#include "ProfilingDebugging/ScopedTimers.h"
#include "Rendering/SkeletalMeshLODModel.h"
#include "Rendering/SkeletalMeshModel.h"
#include "Rendering/SkeletalMeshRenderDataBuild.h"
#include "Serialization/LargeMemoryReader.h"
#include "Serialization/LargeMemoryWriter.h"
#include "SkinnedAssetCompiler.h"
#endif

#if WITH_EDITORONLY_DATA
#include "DerivedDataCache.h"
#include "DerivedDataRequestOwner.h"
#endif

#include "Misc/App.h"
#include "ProfilingDebugging/ResourceSize.h"
#include "Rendering/SkeletalMeshRenderData.h"
#include "Rendering/SkeletalMeshRenderDataInputs.h"
#include "RenderingAvailable.h"
#include "UObject/FortniteMainBranchObjectVersion.h"
#include "UObject/UObjectGlobals.h"
#if WITH_EDITOR
#include "UObject/PackageReload.h"
#endif
#if WITH_EDITOR
#include "GPUSkinVertexFactory.h"
#include "IMeshBuilderModule.h"
#endif

#include UE_INLINE_GENERATED_CPP_BY_NAME(DeformableAssetBase)

DEFINE_LOG_CATEGORY_STATIC(LogChaosDeformableBase, Log, All);

UChaosDeformableAssetBase::UChaosDeformableAssetBase(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
PRAGMA_DISABLE_DEPRECATION_WARNINGS
	, DataflowInstance(this)
PRAGMA_ENABLE_DEPRECATION_WARNINGS
	, MinQualityLevelLOD(0)
	, DisableBelowMinLodStripping(FPerPlatformBool(false))
	, MinLod(0)
	, bSupportRayTracing(true)
	, RayTracingMinLOD(0)
{
	// Add the LODInfo for the default LOD 0
	LODInfo.SetNum(1);

	// Set default skeleton (must be done after having added the LOD)
	SetReferenceSkeleton(nullptr);
}

void UChaosDeformableAssetBase::SetReferenceSkeleton(const FReferenceSkeleton* ReferenceSkeleton)
{
	// Update the reference skeleton
	if (ReferenceSkeleton)
	{
		GetRefSkeleton() = *ReferenceSkeleton;
	}
	else
	{
		// Create a default reference skeleton
		GetRefSkeleton().Empty(1);
		FReferenceSkeletonModifier ReferenceSkeletonModifier(GetRefSkeleton(), nullptr);

		FMeshBoneInfo MeshBoneInfo;
		constexpr const TCHAR* RootName = TEXT("Root");
		MeshBoneInfo.ParentIndex = INDEX_NONE;
#if WITH_EDITORONLY_DATA
		MeshBoneInfo.ExportName = RootName;
#endif
		MeshBoneInfo.Name = FName(RootName);
		ReferenceSkeletonModifier.Add(MeshBoneInfo, FTransform::Identity);
	}
}

TObjectPtr<UDataflowBaseContent> UChaosDeformableAssetBase::CreateDataflowContent()
{
	TObjectPtr<UDataflowBaseContent> DataflowContent = UE::DataflowContextHelpers::CreateNewDataflowContent<UDataflowBaseContent>(this);

	DataflowContent->SetDataflowOwner(this);
	DataflowContent->SetTerminalAsset(this);

	WriteDataflowContent(DataflowContent);

	return DataflowContent;
}

void UChaosDeformableAssetBase::WriteDataflowContent(const TObjectPtr<UDataflowBaseContent>& DataflowContent) const
{
	if (DataflowContent)
	{
		DataflowContent->SetDataflowAsset(GetDataflowInstance().GetDataflowAsset());
		DataflowContent->SetDataflowTerminal(GetDataflowInstance().GetDataflowTerminal().ToString());
	}
}

void UChaosDeformableAssetBase::ReadDataflowContent(const TObjectPtr<UDataflowBaseContent>& DataflowContent)
{
}

const FDataflowInstance& UChaosDeformableAssetBase::GetDataflowInstance() const
{
PRAGMA_DISABLE_DEPRECATION_WARNINGS
	return DataflowInstance;
PRAGMA_ENABLE_DEPRECATION_WARNINGS
}

FDataflowInstance& UChaosDeformableAssetBase::GetDataflowInstance()
{
PRAGMA_DISABLE_DEPRECATION_WARNINGS
	return DataflowInstance;
PRAGMA_ENABLE_DEPRECATION_WARNINGS
}

void UChaosDeformableAssetBase::BeginDestroy()
{
	check(IsInGameThread());

	Super::BeginDestroy();

#if WITH_EDITOR
	UnregisterOnPackageReloadedDelegate();
#endif

	// Release the mesh's render resources now
	ReleaseResources();
}

bool UChaosDeformableAssetBase::IsReadyForFinishDestroy()
{
	if (!Super::IsReadyForFinishDestroy())
	{
		return false;
	}

	ReleaseResources();

	// see if we have hit the resource flush fence
	return ReleaseResourcesFence.IsFenceComplete();
}

void UChaosDeformableAssetBase::PostInitProperties()
{
	Super::PostInitProperties();

#if WITH_EDITOR
	if (!IsTemplate())
	{
		RegisterOnPackageReloadedDelegate();
	}
#endif
}

#if WITH_EDITOR
void UChaosDeformableAssetBase::RegisterOnPackageReloadedDelegate()
{
	UnregisterOnPackageReloadedDelegate();
	FCoreUObjectDelegates::OnPackageReloaded.AddWeakLambda(this, [this](const EPackageReloadPhase PackageReloadPhase, FPackageReloadedEvent* PackageReloadedEvent)
		{
			if (PackageReloadPhase == EPackageReloadPhase::PostPackageFixup && PackageReloadedEvent)
			{
				for (const TPair<UObject*, UObject*>& RepointPair : PackageReloadedEvent->GetRepointedObjects())
				{
					if (RepointPair.Value == this)  // this new object is the one that was reloaded
					{
						constexpr bool bReregisterComponents = true;
						OnAssetChanged(bReregisterComponents);
						break;
					}
				}
			}
		});
}

void UChaosDeformableAssetBase::UnregisterOnPackageReloadedDelegate()
{
	FCoreUObjectDelegates::OnPackageReloaded.RemoveAll(this);
}
#endif

void UChaosDeformableAssetBase::ReregisterComponents() const
{
	// Context goes out of scope, causing the components to be re-registered
	FMultiComponentReregisterContext MultiComponentReregisterContext(GetDependentComponents());
}

void UChaosDeformableAssetBase::FinishAsyncCompilation()
{
#if WITH_EDITOR
	// The async post load would otherwise init the render data that the rebuild deletes
	FSkinnedAssetCompilingManager::Get().FinishCompilation({ this });
#endif
}

void UChaosDeformableAssetBase::OnAssetChanged(const bool bReregisterComponents) const
{
	ensure(IsInGameThread());

	// Context will go out of scope, causing the components to be re-registered, but only when bReregisterComponents is true
	const FMultiComponentReregisterContext MultiComponentReregisterContext(bReregisterComponents ? GetDependentComponents() : TArray<UActorComponent*>());

#if WITH_EDITOR
	for (TObjectIterator<UDeformableSKMClothingAssetBase> ObjectIterator; ObjectIterator; ++ObjectIterator)
	{
		if (UDeformableSKMClothingAssetBase* const ClothingAsset = *ObjectIterator)
		{
			if (ClothingAsset->UsesAsset(this))
			{
				constexpr bool bReregisterComponentsFromClothingAsset = false;  // Reregistration is done at function scope instead
				ClothingAsset->OnAssetChanged(bReregisterComponentsFromClothingAsset);
			}
		}
	}

	// Notify listeners (e.g. UThumbnailManager) that the asset has changed so cached thumbnails get regenerated
	FPropertyChangedEvent EmptyEvent(nullptr);
	FCoreUObjectDelegates::OnObjectPropertyChanged.Broadcast(const_cast<UChaosDeformableAssetBase*>(this), EmptyEvent);
#endif
}

void UChaosDeformableAssetBase::OnPropertyChanged(const bool bReregisterComponents) const
{
	// Context will go out of scope, causing the components to be re-registered, but only when bReregisterComponents is true
	const FMultiComponentReregisterContext MultiComponentReregisterContext(bReregisterComponents ? GetDependentComponents() : TArray<UActorComponent*>());

	// Update the components simulating this asset
	for (TObjectIterator<UChaosDeformableComponentBase> ObjectIterator; ObjectIterator; ++ObjectIterator)
	{
		if (UChaosDeformableComponentBase* const Component = *ObjectIterator)
		{
			if (Component->GetSkinnedAsset() == this)
			{
				Component->UpdateConfigProperties();
			}
		}
	}
	// Update the skeletal mesh components simulating this asset through their clothing data
	for (TObjectIterator<USkeletalMeshComponent> ObjectIterator; ObjectIterator; ++ObjectIterator)
	{
		if (USkeletalMeshComponent* const Component = *ObjectIterator)
		{
			if (Component->GetSkeletalMeshAsset())
			{
				for (const TObjectPtr<UClothingAssetBase>& ClothingAsset : Component->GetSkeletalMeshAsset()->GetPartial<FSkeletalMeshEngineData>().GetMeshClothingAssets())
				{
					if (const UDeformableSKMClothingAssetBase* const SKMClothingAsset = Cast<UDeformableSKMClothingAssetBase>(ClothingAsset))
					{
						if (SKMClothingAsset->UsesAsset(this))
						{
							for (const FClothingSimulationInstance& ClothingSimulationInstance : Component->GetClothingSimulationInstances())
							{
								if (ClothingSimulationInstance.GetClothingSimulationFactory() &&
									ClothingSimulationInstance.GetClothingSimulationFactory()->SupportsAsset(SKMClothingAsset))
								{
									if (UClothingSimulationInteractor* const ClothingSimulationInteractor = ClothingSimulationInstance.GetClothingSimulationInteractor())
									{
										ClothingSimulationInteractor->ClothConfigUpdated();
									}
								}
							}
						}
					}
				}
			}
		}
	}
}

TArray<UActorComponent*> UChaosDeformableAssetBase::GetDependentComponents() const
{
	ensure(IsInGameThread());

	TArray<UActorComponent*> DependentComponents;

	// Find the components rendering this asset, only components of the deformable family can use it
	for (TObjectIterator<UChaosDeformableComponentBase> ObjectIterator; ObjectIterator; ++ObjectIterator)
	{
		if (UChaosDeformableComponentBase* const Component = *ObjectIterator)
		{
			if (Component->GetSkinnedAsset() == this)
			{
				DependentComponents.Emplace(Component);
			}
		}
	}
	// Find the skeletal mesh components simulating this asset through their clothing data, gathering the owner meshes first so the components are walked once
	TSet<const USkeletalMesh*> OwnerMeshes;
	for (TObjectIterator<UDeformableSKMClothingAssetBase> ObjectIterator; ObjectIterator; ++ObjectIterator)
	{
		if (UDeformableSKMClothingAssetBase* const ClothingAsset = *ObjectIterator)
		{
			if (ClothingAsset->UsesAsset(this))
			{
				if (const USkeletalMesh* const OwnerMesh = Cast<USkeletalMesh>(ClothingAsset->GetOuter()))
				{
					OwnerMeshes.Add(OwnerMesh);
				}
			}
		}
	}
	if (!OwnerMeshes.IsEmpty())
	{
		for (TObjectIterator<USkeletalMeshComponent> It; It; ++It)
		{
			if (USkeletalMeshComponent* const Component = *It)
			{
				if (OwnerMeshes.Contains(Component->GetSkeletalMeshAsset()))
				{
					DependentComponents.Add(Component);
				}
			}
		}
	}
	return DependentComponents;
}

#if WITH_EDITOR
void UChaosDeformableAssetBase::PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent)
{
PRAGMA_DISABLE_DEPRECATION_WARNINGS
	if (PropertyChangedEvent.GetPropertyName() == GET_MEMBER_NAME_CHECKED(UChaosDeformableAssetBase, OverlayMaterial))
	{
		// Context goes out of scope, causing the components to be re-registered
		const FMultiComponentReregisterContext MultiComponentReregisterContext(GetDependentComponents());
	}
PRAGMA_ENABLE_DEPRECATION_WARNINGS
	// This invalidates the IDataflowContentOwner, not the Dataflow itself
	InvalidateDataflowContents();

	Super::PostEditChangeProperty(PropertyChangedEvent);
}

void UChaosDeformableAssetBase::BeginBuildInternal(FSkinnedAssetBuildContext& Context)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(UChaosDeformableAssetBase::BeginBuildInternal);

	SetInternalFlags(EInternalObjectFlags::Async);

	// Unregister all instances of this component
	Context.RecreateRenderStateContext = MakeUnique<FSkinnedMeshComponentRecreateRenderStateContext>(this, false);

	// Release the render data resources.
	ReleaseResources();

	// Flush the resource release commands to the rendering thread to ensure that the build doesn't occur while a resource is still
	// allocated, and potentially accessing this asset.
	ReleaseResourcesFence.Wait();

	// Lock all properties that should not be modified/accessed during async post-load
	USkinnedAsset::AcquireAsyncProperty();
}

void UChaosDeformableAssetBase::FinishBuildInternal(FSkinnedAssetBuildContext& Context)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(UChaosDeformableAssetBase::FinishBuildInternal);

	ClearInternalFlags(EInternalObjectFlags::Async);

	USkinnedAsset::ReleaseAsyncProperty();
}

void UChaosDeformableAssetBase::ConvertMinLodToQualityLevel()
{
	// Also test the default value, since the per-platform data can have Default != 0 and no per-platform overrides
	const bool bConvertMinLODData = (MinQualityLevelLOD.PerQuality.Num() == 0 && MinQualityLevelLOD.Default == 0) && (MinLod.PerPlatform.Num() != 0 || MinLod.Default != 0);
	if (IsMinLodQualityLevelEnable() && bConvertMinLODData)
	{
		constexpr bool bRequireAllPlatformsKnownTrue = true;
		MinQualityLevelLOD.ConvertQualityLevelDataUsingCVar(MinLod.PerPlatform, MinLod.Default, bRequireAllPlatformsKnownTrue);
	}
}
#endif  // WITH_EDITOR

void UChaosDeformableAssetBase::MatchLODInfoToCookedRenderData()
{
	// The cooked render data is what gets drawn, so LODInfo is sized to its LOD count
	if (const int32 NumCookedLODs = FMath::Max(GetResourceForRendering()->LODRenderData.Num(), 1);
		NumCookedLODs != LODInfo.Num())
	{
		const int32 NumPreviousLODInfoEntries = LODInfo.Num();
		LODInfo.SetNum(NumCookedLODs);
		SetDefaultScreenSizes(NumPreviousLODInfoEntries);
		UE_LOGF(LogChaosDeformableBase, Display,
			"[%ls] Serialize: reconciled LODInfo from %d to %d entries to match the cooked render LODs.",
			*GetName(), NumPreviousLODInfoEntries, NumCookedLODs);
	}
}

bool UChaosDeformableAssetBase::SerializeCookedRenderData(FArchive& Ar)
{
	if (Ar.IsLoading())
	{
		SetResourceForRendering(MakeUnique<FSkeletalMeshRenderData>());
		UE::SkeletalMeshRenderData::Serialize(*GetResourceForRendering(), Ar, *this);
		PostSerializeCookedRenderData();
#if WITH_EDITOR
		EstablishCookedHeadKey();
#else
		UE_LOGF(LogChaosDeformableBase, Display, "[%ls] Serialize: cooked load.", *GetName());
#endif
	}
	else if (Ar.IsSaving())
	{
#if WITH_EDITOR
		FSkeletalMeshRenderData* const LocalRenderData = GetSerializeRenderData(Ar);
		if (!LocalRenderData)
		{
			return false;  // SetError already called inside GetSerializeRenderData
		}
		UE::SkeletalMeshRenderData::Serialize(*LocalRenderData, Ar, *this);
#else
		UE::SkeletalMeshRenderData::Serialize(*GetResourceForRendering(), Ar, *this);
#endif
	}
	else if (FSkeletalMeshRenderData* const RenderData = GetResourceForRendering())
	{
		UE::SkeletalMeshRenderData::Serialize(*RenderData, Ar, *this);
	}
	return true;
}

void UChaosDeformableAssetBase::Serialize(FArchive& Ar)
{
	Super::Serialize(Ar);

	Ar.UsingCustomVersion(FFortniteMainBranchObjectVersion::GUID);

	if (Ar.CustomVer(FFortniteMainBranchObjectVersion::GUID) < FFortniteMainBranchObjectVersion::AddClothAssetBase)
	{
		return;
	}
	Ar << GetRefSkeleton();
}

void UChaosDeformableAssetBase::PostLoad()
{
	Super::PostLoad();

	GetDataflowInstance().PostLoad();
}

void UChaosDeformableAssetBase::GetResourceSizeEx(FResourceSizeEx& CumulativeResourceSize)
{
	Super::GetResourceSizeEx(CumulativeResourceSize);

	if (GetResourceForRendering())
	{
		GetResourceForRendering()->GetResourceSizeEx(CumulativeResourceSize);
	}
	if (!GetClass()->HasAnyClassFlags(CLASS_Abstract))  // The simulation model accessors are pure virtual on the abstract classes
	{
		for (int32 ModelIndex = 0; ModelIndex < GetNumSimulationModels(); ++ModelIndex)
		{
			if (const TSharedPtr<const FChaosDeformableSimulationModelBase> SimulationModel = GetSimulationModel(ModelIndex))
			{
				ConstCastSharedPtr<FChaosDeformableSimulationModelBase>(SimulationModel)->GetResourceSizeEx(CumulativeResourceSize);
			}
		}
	}
}

#if !UE_BUILD_SHIPPING
FString UChaosDeformableAssetBase::BuildMemoryReport() const
{
	FString MemoryReport;
	MemoryReport.Appendf(TEXT("---- Memory report for [%s] [%s] ----"), *GetClass()->GetName(), *GetName());

	FResourceSizeEx RenderDataResourceSize;
	if (FSkeletalMeshRenderData* const RenderData = GetResourceForRendering())  // FSkeletalMeshRenderData::GetResourceSizeEx isn't const
	{
		for (int32 LodIndex = 0; LodIndex < RenderData->LODRenderData.Num(); ++LodIndex)
		{
			FResourceSizeEx LODRenderDataResourceSize;
			RenderData->LODRenderData[LodIndex].GetResourceSizeEx(LODRenderDataResourceSize);
			MemoryReport.Appendf(TEXT("\n LODRenderData LOD%d size: %zu bytes"), LodIndex, LODRenderDataResourceSize.GetTotalMemoryBytes());
		}
		RenderData->GetResourceSizeEx(RenderDataResourceSize);
	}
	MemoryReport.Appendf(TEXT("\n Total RenderData size: %zu bytes"), RenderDataResourceSize.GetTotalMemoryBytes());

	FResourceSizeEx SimulationModelsResourceSize;
	for (int32 ModelIndex = 0; ModelIndex < GetNumSimulationModels(); ++ModelIndex)
	{
		if (const TSharedPtr<FChaosDeformableSimulationModelBase> SimulationModel = ConstCastSharedPtr<FChaosDeformableSimulationModelBase>(GetSimulationModel(ModelIndex)))
		{
			for (int32 LodIndex = 0; LodIndex < SimulationModel->GetNumLods(); ++LodIndex)
			{
				FResourceSizeEx SimulationLodModelResourceSize;
				SimulationModel->DeformableSimulationLodModels[LodIndex].GetResourceSizeEx(SimulationLodModelResourceSize);
				MemoryReport.Appendf(TEXT("\n SimulationModel%d LOD%d size: %zu bytes"), ModelIndex, LodIndex, SimulationLodModelResourceSize.GetTotalMemoryBytes());
			}
			SimulationModel->GetResourceSizeEx(SimulationModelsResourceSize);
		}
	}
	MemoryReport.Appendf(TEXT("\n Total SimulationModel(s) size: %zu bytes"), SimulationModelsResourceSize.GetTotalMemoryBytes());

	const int64 TotalResourceSize = RenderDataResourceSize.GetTotalMemoryBytes() + SimulationModelsResourceSize.GetTotalMemoryBytes();
	MemoryReport.Appendf(TEXT("\n Total resource size for [%s]: %lld bytes (%.3f MB)"), *GetName(), TotalResourceSize, (float)TotalResourceSize / (1024.f * 1024.f));

	FResourceSizeEx CumulativeResourceSize(EResourceSizeMode::EstimatedTotal);
	const_cast<UChaosDeformableAssetBase*>(this)->GetResourceSizeEx(CumulativeResourceSize);  // UObject::GetResourceSizeEx isn't const
	const int64 TotalSize = CumulativeResourceSize.GetTotalMemoryBytes();
	MemoryReport.Appendf(TEXT("\n Total size for [%s]: %lld bytes (%.3f MB)"), *GetName(), TotalSize, (float)TotalSize / (1024.f * 1024.f));
	return MemoryReport;
}
#endif

FSkeletalMeshLODInfo* UChaosDeformableAssetBase::GetLODInfo(int32 Index)
{
	return LODInfo.IsValidIndex(Index) ? &LODInfo[Index] : nullptr;
}

const FSkeletalMeshLODInfo* UChaosDeformableAssetBase::GetLODInfo(int32 Index) const
{
	return LODInfo.IsValidIndex(Index) ? &LODInfo[Index] : nullptr;
}

FReferenceSkeleton& UChaosDeformableAssetBase::GetRefSkeleton()
{
	WaitUntilAsyncPropertyReleased(EChaosDeformableAssetBaseAsyncProperties::RefSkeleton);
PRAGMA_DISABLE_DEPRECATION_WARNINGS
	return RefSkeleton;
PRAGMA_ENABLE_DEPRECATION_WARNINGS
}
const FReferenceSkeleton& UChaosDeformableAssetBase::GetRefSkeleton() const
{
	WaitUntilAsyncPropertyReleased(EChaosDeformableAssetBaseAsyncProperties::RefSkeleton, ESkinnedAssetAsyncPropertyLockType::ReadOnly);
PRAGMA_DISABLE_DEPRECATION_WARNINGS
	return RefSkeleton;
PRAGMA_ENABLE_DEPRECATION_WARNINGS
}

FSkeletalMeshRenderData* UChaosDeformableAssetBase::GetResourceForRendering() const
{
	WaitUntilAsyncPropertyReleased(EChaosDeformableAssetBaseAsyncProperties::RenderData);
	return SkeletalMeshRenderData.Get();
}

UMaterialInterface* UChaosDeformableAssetBase::GetOverlayMaterial() const
{
	WaitUntilAsyncPropertyReleased(EChaosDeformableAssetBaseAsyncProperties::OverlayMaterial, ESkinnedAssetAsyncPropertyLockType::ReadOnly);
PRAGMA_DISABLE_DEPRECATION_WARNINGS
	return OverlayMaterial;
PRAGMA_ENABLE_DEPRECATION_WARNINGS
}

float UChaosDeformableAssetBase::GetOverlayMaterialMaxDrawDistance() const
{
	WaitUntilAsyncPropertyReleased(EChaosDeformableAssetBaseAsyncProperties::OverlayMaterialMaxDrawDistance, ESkinnedAssetAsyncPropertyLockType::ReadOnly);
PRAGMA_DISABLE_DEPRECATION_WARNINGS
	return OverlayMaterialMaxDrawDistance;
PRAGMA_ENABLE_DEPRECATION_WARNINGS
}

const FMeshUVChannelInfo* UChaosDeformableAssetBase::GetUVChannelData(int32 MaterialIndex) const
{
	if (GetMaterials().IsValidIndex(MaterialIndex))
	{
		// TODO: enable ensure when UVChannelData is setup
		//ensure(GetMaterials()[MaterialIndex].UVChannelData.bInitialized);
		return &GetMaterials()[MaterialIndex].UVChannelData;
	}

	return nullptr;
}

int32 UChaosDeformableAssetBase::GetMinLodIdx(bool bForceLowestLODIdx) const
{
	// Derived assets that opt into quality-level minimum LODs override IsMinLodQualityLevelEnable and GetMinLodQualityLevel
	if (IsMinLodQualityLevelEnable())
	{
		return bForceLowestLODIdx ? GetQualityLevelMinLod().GetLowestValue() : GetQualityLevelMinLod().GetValue(GetMinLodQualityLevel());
	}
	return GetMinLod().GetValue();
}

bool UChaosDeformableAssetBase::GetHasVertexColors() const
{
	WaitUntilAsyncPropertyReleased(EChaosDeformableAssetBaseAsyncProperties::HasVertexColors, ESkinnedAssetAsyncPropertyLockType::ReadOnly);
PRAGMA_DISABLE_DEPRECATION_WARNINGS
	return bHasVertexColors != 0;
PRAGMA_ENABLE_DEPRECATION_WARNINGS
}

int32 UChaosDeformableAssetBase::GetPlatformMinLODIdx(const ITargetPlatform* TargetPlatform) const
{
#if WITH_EDITOR
	check(TargetPlatform);
	if (IsMinLodQualityLevelEnable())
	{
		// get all supported quality level from scalability + engine ini files
		return GetQualityLevelMinLod().GetValueForPlatform(TargetPlatform);
	}
	else
	{
		return GetMinLod().GetValueForPlatform(*TargetPlatform->IniPlatformName());
	}
#else
	return 0;
#endif
}

bool UChaosDeformableAssetBase::IsMinLodQualityLevelEnable() const
{
	return false;
}

void UChaosDeformableAssetBase::SetOverlayMaterial(UMaterialInterface* NewOverlayMaterial)
{
	WaitUntilAsyncPropertyReleased(EChaosDeformableAssetBaseAsyncProperties::OverlayMaterial);
PRAGMA_DISABLE_DEPRECATION_WARNINGS
	OverlayMaterial = NewOverlayMaterial;
PRAGMA_ENABLE_DEPRECATION_WARNINGS
}

void UChaosDeformableAssetBase::SetOverlayMaterialMaxDrawDistance(float InMaxDrawDistance)
{
	WaitUntilAsyncPropertyReleased(EChaosDeformableAssetBaseAsyncProperties::OverlayMaterialMaxDrawDistance);
PRAGMA_DISABLE_DEPRECATION_WARNINGS
	OverlayMaterialMaxDrawDistance = InMaxDrawDistance;
PRAGMA_ENABLE_DEPRECATION_WARNINGS
}

void UChaosDeformableAssetBase::SetDataflow(UDataflow* InDataflow)
{
	GetDataflowInstance().SetDataflowAsset(InDataflow);
}

UDataflow* UChaosDeformableAssetBase::GetDataflow()
{
	return GetDataflowInstance().GetDataflowAsset();
}

const UDataflow* UChaosDeformableAssetBase::GetDataflow() const
{
	return GetDataflowInstance().GetDataflowAsset();
}

void UChaosDeformableAssetBase::InitResources()
{
	LLM_SCOPE_BYNAME(TEXT("ChaosDeformableAssetBase/InitResources"));

	// Build the material channel data used by the texture streamer
	UpdateUVChannelData(false);

	if (SkeletalMeshRenderData.IsValid())
	{
		UE::SkeletalMeshRenderData::InitResources(*SkeletalMeshRenderData, GetHasVertexColors(), *this);
	}
}

#if WITH_EDITOR
// Assets init their render resources at the end of PostLoad or of a build, only when the process can render.
UE::RenderCore::FOnRenderingAvailableRegistration UChaosDeformableAssetBase::RenderingAvailableRegistration(ERenderingAvailablePhase::Resources, &UChaosDeformableAssetBase::HandleRenderingAvailable);

void UChaosDeformableAssetBase::HandleRenderingAvailable()
{
	UE::RenderCore::RedoForAllObjects<UChaosDeformableAssetBase>([](UChaosDeformableAssetBase& Asset)
	{
		if (Asset.GetResourceForRendering() && !Asset.GetResourceForRendering()->IsInitialized())
		{
			Asset.InitResources();
			return;
		}
	});
}
#endif // WITH_EDITOR

void UChaosDeformableAssetBase::ReleaseResources()
{
	if (SkeletalMeshRenderData && SkeletalMeshRenderData->IsInitialized())
	{
		if (GIsEditor && !GIsPlayInEditorWorld)
		{
			// Flush the rendering command to be sure there is no command left that can create/modify a rendering resource
			FlushRenderingCommands();
		}

		UE::SkeletalMeshRenderData::ReleaseResources(*SkeletalMeshRenderData);

		// Insert a fence to signal when these commands completed
		ReleaseResourcesFence.BeginFence();
	}
}

void UChaosDeformableAssetBase::CalculateInvRefMatrices()
{
	auto GetRefPoseMatrix = [this](int32 BoneIndex)->FMatrix
		{
			check(BoneIndex >= 0 && BoneIndex < GetRefSkeleton().GetRawBoneNum());
			FTransform BoneTransform = GetRefSkeleton().GetRawRefBonePose()[BoneIndex];
			BoneTransform.NormalizeRotation();  // Make sure quaternion is normalized!
			return BoneTransform.ToMatrixWithScale();
		};

	const int32 NumRealBones = GetRefSkeleton().GetRawBoneNum();

	RefBasesInvMatrix.Empty(NumRealBones);
	RefBasesInvMatrix.AddUninitialized(NumRealBones);

	// Reset cached mesh-space ref pose
	TArray<FMatrix> ComposedRefPoseMatrices;
	ComposedRefPoseMatrices.SetNumUninitialized(NumRealBones);

	// Precompute the Mesh.RefBasesInverse
	for (int32 BoneIndex = 0; BoneIndex < NumRealBones; ++BoneIndex)
	{
		// Render the default pose
		ComposedRefPoseMatrices[BoneIndex] = GetRefPoseMatrix(BoneIndex);

		// Construct mesh-space skeletal hierarchy
		if (BoneIndex > 0)
		{
			int32 Parent = GetRefSkeleton().GetRawParentIndex(BoneIndex);
			ComposedRefPoseMatrices[BoneIndex] = ComposedRefPoseMatrices[BoneIndex] * ComposedRefPoseMatrices[Parent];
		}

		FVector XAxis, YAxis, ZAxis;
		ComposedRefPoseMatrices[BoneIndex].GetScaledAxes(XAxis, YAxis, ZAxis);
		if (XAxis.IsNearlyZero(UE_SMALL_NUMBER) &&
			YAxis.IsNearlyZero(UE_SMALL_NUMBER) &&
			ZAxis.IsNearlyZero(UE_SMALL_NUMBER))
		{
			// This is not allowed, warn them
			UE_LOGF(
				LogChaosDeformableBase,
				Warning,
				"Reference Pose for asset %ls for joint (%ls) includes NIL matrix. Zero scale isn't allowed on ref pose.",
				*GetPathName(),
				*GetRefSkeleton().GetBoneName(BoneIndex).ToString());
		}

		// Precompute inverse so we can use from-refpose-skin vertices
		RefBasesInvMatrix[BoneIndex] = FMatrix44f(ComposedRefPoseMatrices[BoneIndex].Inverse());
	}
}

void UChaosDeformableAssetBase::SetResourceForRendering(TUniquePtr<FSkeletalMeshRenderData>&& InSkeletalMeshRenderData)
{
	WaitUntilAsyncPropertyReleased(EChaosDeformableAssetBaseAsyncProperties::RenderData);
	SkeletalMeshRenderData = MoveTemp(InSkeletalMeshRenderData);
}

void UChaosDeformableAssetBase::SetHasVertexColors(bool InbHasVertexColors)
{
	WaitUntilAsyncPropertyReleased(EChaosDeformableAssetBaseAsyncProperties::HasVertexColors);
PRAGMA_DISABLE_DEPRECATION_WARNINGS
	bHasVertexColors = InbHasVertexColors;
PRAGMA_ENABLE_DEPRECATION_WARNINGS
}

FString UChaosDeformableAssetBase::GetAsyncPropertyName(uint64 Property) const
{
	return StaticEnum<EChaosDeformableAssetBaseAsyncProperties>()->GetValueOrBitfieldAsString(Property);
}

void UChaosDeformableAssetBase::BeginPostLoadInternal(FSkinnedAssetPostLoadContext& Context)
{
#if WITH_EDITOR
	TRACE_CPUPROFILER_EVENT_SCOPE(UChaosDeformableAssetBase::BeginPostLoadInternal);

	checkf(IsInGameThread(), TEXT("Cannot execute function UChaosDeformableAssetBase::BeginPostLoadInternal asynchronously. Asset: %s"), *GetFullName());
	SetInternalFlags(EInternalObjectFlags::Async);

	// Lock all properties that should not be modified/accessed during async post-load
	USkinnedAsset::AcquireAsyncProperty();

	// This scope allows us to use any locked properties without causing stalls
	FSkinnedAssetAsyncBuildScope AsyncBuildScope(this);

	BeginPostLoadAssetImpl(Context);
#endif
}

void UChaosDeformableAssetBase::ExecutePostLoadInternal(FSkinnedAssetPostLoadContext& Context)
{
#if WITH_EDITOR
	TRACE_CPUPROFILER_EVENT_SCOPE(UChaosDeformableAssetBase::ExecutePostLoadInternal);

	// This scope allows us to use any locked properties without causing stalls
	FSkinnedAssetAsyncBuildScope AsyncBuildScope(this);

	ExecutePostLoadAssetImpl(Context);
#endif
}

void UChaosDeformableAssetBase::FinishPostLoadInternal(FSkinnedAssetPostLoadContext& Context)
{
#if WITH_EDITOR
	TRACE_CPUPROFILER_EVENT_SCOPE(UChaosDeformableAssetBase::FinishPostLoadInternal);

	checkf(IsInGameThread(), TEXT("Cannot execute function UChaosDeformableAssetBase::FinishPostLoadInternal asynchronously. Asset: %s"), *GetFullName());
	ClearInternalFlags(EInternalObjectFlags::Async);

	// This scope allows us to use any locked properties without causing stalls
	FSkinnedAssetAsyncBuildScope AsyncBuildScope(this);

	// Match Bounds to the just-produced render data, otherwise rely on the serialized bounds
	if (Context.bHasCachedDerivedData)
	{
		CalculateBounds();
	}
#endif

	if (FApp::CanEverRender())
	{
		InitResources();
	}
	else
	{
		// Update any missing data when cooking.
		UpdateUVChannelData(false);
	}

	CalculateInvRefMatrices();

#if WITH_EDITOR
	USkinnedAsset::ReleaseAsyncProperty();
#endif
}

#if WITH_EDITOR
namespace UE::Chaos::DeformableAssetBase::Private
{
	// Show the piece-GUID portion of the suffix (between "<Prefix>_<version>_" and the "_<NumLODs>" separator)
	static FString FormatDDCKeyTail(const FString& Key)
	{
		const int32 FirstUnderscore = Key.Find(TEXT("_"));
		const int32 SecondUnderscore = FirstUnderscore != INDEX_NONE ?
			Key.Find(TEXT("_"), ESearchCase::CaseSensitive, ESearchDir::FromStart, FirstUnderscore + 1) :
			INDEX_NONE;
		if (SecondUnderscore == INDEX_NONE)
		{
			return Key;
		}
		const int32 ThirdUnderscore = Key.Find(TEXT("_"), ESearchCase::CaseSensitive, ESearchDir::FromStart, SecondUnderscore + 1);
		return ThirdUnderscore == INDEX_NONE ?
			Key.Mid(SecondUnderscore + 1) :
			Key.Mid(SecondUnderscore + 1, ThirdUnderscore - SecondUnderscore - 1);
	}
}

void UChaosDeformableAssetBase::AppendBuildSettingsToDDCKey(FString& InOutKeySuffix, const ITargetPlatform* TargetPlatform)
{
	// Max GPU skin bones (deprecated, kept for DDC key backward compatibility)
PRAGMA_DISABLE_DEPRECATION_WARNINGS
	const int32 MaxGPUSkinBones = FGPUBaseSkinVertexFactory::GetMaxGPUSkinBones(TargetPlatform);
PRAGMA_ENABLE_DEPRECATION_WARNINGS
	InOutKeySuffix += FString::FromInt(MaxGPUSkinBones);

	// Mesh builder module settings
	IMeshBuilderModule::GetForPlatform(TargetPlatform).AppendToDDCKey(InOutKeySuffix, EMeshBuilderDDCKeyFlags::Skeletal);

	// Unlimited bone influences mode
	const bool bUnlimitedBoneInfluences = FGPUBaseSkinVertexFactory::GetUnlimitedBoneInfluences(TargetPlatform);
	InOutKeySuffix += bUnlimitedBoneInfluences ? TEXT("1") : TEXT("0");

	// Default bone influence limit
	InOutKeySuffix += FString::FromInt(
		GetDefault<URendererSettings>()->DefaultBoneInfluenceLimit.GetValueForPlatform(
			*TargetPlatform->IniPlatformName()));

	// LODInfo build GUIDs
PRAGMA_DISABLE_DEPRECATION_WARNINGS
	TArray<FSkeletalMeshLODInfo>& LODInfos = GetLODInfoArray();
PRAGMA_ENABLE_DEPRECATION_WARNINGS
	for (int32 LODIndex = 0; LODIndex < GetLODNum(); ++LODIndex)
	{
		check(LODInfos.IsValidIndex(LODIndex));
		FSkeletalMeshLODInfo& LOD = LODInfos[LODIndex];
		LOD.BuildGUID = LOD.ComputeDeriveDataCacheKey(nullptr);
		InOutKeySuffix += LOD.BuildGUID.ToString(EGuidFormats::Digits);
	}
}

void UChaosDeformableAssetBase::CacheDerivedData(FSkinnedAssetCompilationContext* Context)
{
	using namespace UE::Chaos::DeformableAssetBase::Private;
	TRACE_CPUPROFILER_EVENT_SCOPE(UChaosDeformableAssetBase::CacheDerivedData);

	// Try DDC fetch for the running platform. On hit, sets render data and reconciles LODInfo to it,
	// re-stamping the head key and storing the render data under it once when the render data is non-empty.
	// On miss, render data is not set, caller should do full Build + StoreDerivedData.
	ITargetPlatform* const RunningPlatform = GetTargetPlatformManagerRef().GetRunningTargetPlatform();
	if (!RunningPlatform)
	{
		UE_LOGF(LogChaosDeformableBase, Warning, "[%ls] DDC fetch skipped: no running target platform.", *GetName());
		return;
	}

	const FString Key = BuildDerivedDataKey(RunningPlatform);

	if (ShouldStripRenderData())
	{
		// Stripped asset: install an empty resource keyed to the running platform; no DDC fetch or source build.
		SetResourceForRendering(MakeUnique<FSkeletalMeshRenderData>());
		GetResourceForRendering()->DerivedDataKey = Key;
		UE_LOGF(LogChaosDeformableBase, Display,
			"[%ls] Stripped: empty render data for [%ls] (key=%ls).",
			*GetName(), *RunningPlatform->PlatformName(), *FormatDDCKeyTail(Key));
		return;
	}

	FSharedBuffer DerivedData;
	double FetchSeconds = 0.0;
	{
		using namespace UE::DerivedData;
		FScopedDurationTimer Timer(FetchSeconds);
		FRequestOwner BlockingOwner(EPriority::Blocking);
		GetCache().GetValue({{{GetPathName()}, ConvertLegacyCacheKey(Key)}}, BlockingOwner,
			[&DerivedData](FCacheGetValueResponse&& Response)
			{
				if (Response.Status == EStatus::Ok && Response.Value.GetRawSize() > 0)
				{
					DerivedData = Response.Value.GetData().Decompress();
				}
			});
		BlockingOwner.Wait();
	}

	if (DerivedData)
	{
		SetResourceForRendering(MakeUnique<FSkeletalMeshRenderData>());
		FLargeMemoryReader Ar(static_cast<const uint8*>(DerivedData.GetData()), int64(DerivedData.GetSize()), ELargeMemoryReaderFlags::Persistent);
		UE::SkeletalMeshRenderData::Serialize(*GetResourceForRendering(), Ar, *this);
		GetResourceForRendering()->DerivedDataKey = Key;
		UE_LOGF(LogChaosDeformableBase, Display,
			"[%ls] DDC hit: loaded %" INT64_FMT " bytes for [%ls] in %.1f ms (key=%ls).",
			*GetName(),
			int64(DerivedData.GetSize()),
			*RunningPlatform->PlatformName(),
			FetchSeconds * 1000.0,
			*FormatDDCKeyTail(Key));

		// The renderer indexes LODInfo once per render LOD, so LODInfo is sized to the fetched render data,
		// floored at the one LOD minimum a built asset always has.
		if (const int32 NumFetchedLODs = FMath::Max(GetResourceForRendering()->LODRenderData.Num(), 1);
			NumFetchedLODs != LODInfo.Num())
		{
			const int32 NumPreviousLODInfoEntries = LODInfo.Num();
			LODInfo.SetNum(NumFetchedLODs);
			SetDefaultScreenSizes(NumPreviousLODInfoEntries);

			// Resizing LODInfo changed the key the platform walk asserts against, so the head key is re-stamped.
			// The fetched render data is stored under the new key only when it is non-empty and not already cached.
			const FString ReconciledKey = BuildDerivedDataKey(RunningPlatform);
			auto CachedDataProbablyExists = [this, &ReconciledKey]
			{
				using namespace UE::DerivedData;
				bool bExists = false;
				FRequestOwner BlockingOwner(EPriority::Blocking);
				GetCache().GetValue({{{GetPathName()}, ConvertLegacyCacheKey(ReconciledKey), ECachePolicy::Query | ECachePolicy::SkipData}}, BlockingOwner,
					[&bExists](FCacheGetValueResponse&& Response) { bExists = Response.Status == EStatus::Ok; });
				BlockingOwner.Wait();
				return bExists;
			};
			if (GetResourceForRendering()->LODRenderData.Num() && !CachedDataProbablyExists())
			{
				StoreDerivedData();
			}
			else
			{
				GetResourceForRendering()->DerivedDataKey = ReconciledKey;
			}

			// The new count only reaches the package on a re-save.
			// A cook has nothing to re-save and its warnings can become errors, so it logs at Display instead.
			if (!IsRunningCookCommandlet() && !UE::GetIsCookerLoadingPackage())
			{
				UE_LOGF(LogChaosDeformableBase, Warning,
					"[%ls] DDC hit: reconciled LODInfo from %d to %d entries to match the fetched render LODs. The package needs to be re-saved.",
					*GetName(), NumPreviousLODInfoEntries, NumFetchedLODs);
			}
			else
			{
				UE_LOGF(LogChaosDeformableBase, Display,
					"[%ls] DDC hit: reconciled LODInfo from %d to %d entries to match the fetched render LODs.",
					*GetName(), NumPreviousLODInfoEntries, NumFetchedLODs);
			}
		}
	}
	else
	{
		UE_LOGF(LogChaosDeformableBase, Display,
			"[%ls] DDC miss for [%ls] in %.1f ms (key=%ls).",
			*GetName(),
			*RunningPlatform->PlatformName(),
			FetchSeconds * 1000.0,
			*FormatDDCKeyTail(Key));
	}
}

void UChaosDeformableAssetBase::StoreDerivedData()
{
	using namespace UE::Chaos::DeformableAssetBase::Private;
	TRACE_CPUPROFILER_EVENT_SCOPE(UChaosDeformableAssetBase::StoreDerivedData);

	if (!GetResourceForRendering() || GetResourceForRendering()->LODRenderData.Num() == 0)
	{
		UE_LOGF(LogChaosDeformableBase, Warning, "[%ls] DDC store skipped: no render data.", *GetName());
		return;
	}

	ITargetPlatform* const RunningPlatform = GetTargetPlatformManagerRef().GetRunningTargetPlatform();
	if (!RunningPlatform)
	{
		UE_LOGF(LogChaosDeformableBase, Warning, "[%ls] DDC store skipped: no running target platform.", *GetName());
		return;
	}

	const FString Key = BuildDerivedDataKey(RunningPlatform);

	// Skip DDC store for transient/preview assets but still set the head key so IsInitialBuildDone() reports true
	if (GetOutermost() == GetTransientPackage())
	{
		GetResourceForRendering()->DerivedDataKey = Key;
		UE_LOGF(LogChaosDeformableBase, Verbose, "[%ls] DDC store skipped: transient asset.", *GetName());
		return;
	}

	int64 DerivedDataSize = 0;
	double StoreSeconds = 0.0;
	{
		FScopedDurationTimer Timer(StoreSeconds);
		// FLargeMemoryWriter matches UE::SkeletalMeshRenderData::Cache's archive choice, which is the
		// engine's standard pattern for routing UE::SkeletalMeshRenderData::Serialize bytes through DDC.
		FLargeMemoryWriter Ar(0, /*bIsPersistent=*/true);
		UE::SkeletalMeshRenderData::Serialize(*GetResourceForRendering(), Ar, *this);
		DerivedDataSize = Ar.TotalSize();
		using namespace UE::DerivedData;
		FRequestOwner AsyncOwner(EPriority::Normal);
		GetCache().PutValue({{{GetPathName()}, ConvertLegacyCacheKey(Key),
			FValue::Compress(FSharedBuffer::TakeOwnership(Ar.ReleaseOwnership(), uint64(DerivedDataSize), FMemory::Free)), ECachePolicy::Default}}, AsyncOwner);
		AsyncOwner.KeepAlive();
	}
	GetResourceForRendering()->DerivedDataKey = Key;

	UE_LOGF(LogChaosDeformableBase, Display,
		"[%ls] DDC store: %" INT64_FMT " bytes for [%ls] in %.1f ms (key=%ls).",
		*GetName(), DerivedDataSize, *RunningPlatform->PlatformName(),
		StoreSeconds * 1000.0, *FormatDDCKeyTail(Key));
}

bool UChaosDeformableAssetBase::BuildLODModel(FSkeletalMeshRenderData& RenderData, const ITargetPlatform* TargetPlatform, int32 LODIndex)
{
	UE_LOGF(LogChaosDeformableBase, Verbose,
		"[%ls] BuildLODModel: LOD %d for [%ls].",
		*GetName(),
		LODIndex,
		TargetPlatform ? *TargetPlatform->PlatformName() : TEXT("(null)"));
	// Fill the LOD model from the running-platform render data, Cache() then converts it into this platform's RenderData
	check(GetImportedModel() && GetImportedModel()->LODModels.IsValidIndex(LODIndex));
	const FSkeletalMeshRenderData* const SourceRenderData = GetResourceForRendering();
	check(SourceRenderData && SourceRenderData->LODRenderData.IsValidIndex(LODIndex));
	UE::Chaos::DeformableAssetBase::BuildLODModel(
		GetImportedModel()->LODModels[LODIndex],
		SourceRenderData->LODRenderData[LODIndex],
		TargetPlatform);
	return true;
}

void UChaosDeformableAssetBase::PrepareMeshModel()
{
	const FSkeletalMeshRenderData* const SourceRenderData = GetResourceForRendering();
	const int32 NumLods = (SourceRenderData && SourceRenderData->LODRenderData.Num() > 0) ?
		SourceRenderData->LODRenderData.Num() : 1;

	MeshModel = MakeShared<FSkeletalMeshModel>();
	MeshModel->LODModels.Reset(NumLods);
	for (int32 LodIndex = 0; LodIndex < NumLods; ++LodIndex)
	{
		MeshModel->LODModels.Add(new FSkeletalMeshLODModel());
	}

	UE_LOGF(LogChaosDeformableBase, Verbose, "[%ls] PrepareMeshModel: NumLODs=%d.", *GetName(), NumLods);
}

bool UChaosDeformableAssetBase::IsInitialBuildDone() const
{
	// The DerivedDataKey is set only after Build->StoreDerivedData, CacheDerivedData (DDC hit), or Serialize cooked-load
	const FSkeletalMeshRenderData* const RenderData = GetResourceForRendering();
	return RenderData && !RenderData->DerivedDataKey.IsEmpty();
}

FSkeletalMeshRenderData& UChaosDeformableAssetBase::GetPlatformSkeletalMeshRenderData(const ITargetPlatform* TargetPlatform, bool bIsSerializeSaving)
{
	using namespace UE::Chaos::DeformableAssetBase::Private;
	check(TargetPlatform);

	FSkeletalMeshRenderData* const HeadRenderData = GetResourceForRendering();
	check(HeadRenderData);

	if (GetOutermost()->bIsCookedForEditor)
	{
		// Cooked-for-editor packages can't rebuild for other platforms - the head is the only data we have.
		UE_LOGF(LogChaosDeformableBase, Verbose,
			"[%ls] GetPlatformRenderData: cooked-for-editor, returning head for [%ls].",
			*GetName(),
			*TargetPlatform->PlatformName());
		return *HeadRenderData;
	}

	// Unbuilt asset: no source, no DDC entry, no key on the head. Avoid running Cache() against the empty
	// placeholder for non-host platforms, which would silently produce empty per-platform render data
	if (HeadRenderData->DerivedDataKey.IsEmpty())
	{
		UE_LOGF(LogChaosDeformableBase, Error,
			"[%ls] GetPlatformRenderData: asset is unbuilt; returning empty head render data for [%ls] (no per-platform Cache).",
			*GetName(), *TargetPlatform->PlatformName());
		return *HeadRenderData;
	}

	// Linked-list invariant: the head's DerivedDataKey is the running platform's key.
	// CacheDerivedData (DDC hit), StoreDerivedData (DDC miss), and Serialize() cooked-load all establish this.
	const ITargetPlatform* const RunningPlatform = GetTargetPlatformManagerRef().GetRunningTargetPlatform();
	check(RunningPlatform);
	const FString RunningPlatformDerivedDataKey = BuildDerivedDataKey(RunningPlatform);
	checkf(HeadRenderData->DerivedDataKey == RunningPlatformDerivedDataKey,
		TEXT("Head linked-list render data must hold the running platform's data."));

	const FString PlatformDerivedDataKey = BuildDerivedDataKey(TargetPlatform);
	FSkeletalMeshRenderData* PlatformRenderData = HeadRenderData;
	while (PlatformRenderData && PlatformRenderData->DerivedDataKey != PlatformDerivedDataKey)
	{
		PlatformRenderData = PlatformRenderData->NextCachedRenderData.Get();
	}

	if (!PlatformRenderData)
	{
		PlatformRenderData = new FSkeletalMeshRenderData();

		if (ShouldStripRenderData())
		{
			// Stripped asset: no render mesh on any platform. Key it so future walks match and the head invariant holds.
			PlatformRenderData->DerivedDataKey = PlatformDerivedDataKey;

			UE_LOGF(LogChaosDeformableBase, Display,
				"[%ls] GetPlatformRenderData: stripped, empty render data for [%ls] (key=%ls).",
				*GetName(),
				*TargetPlatform->PlatformName(),
				*FormatDDCKeyTail(PlatformDerivedDataKey));
		}
		else
		{
			// Prepare the mesh model for BuildLODModel (only needed on cache miss)
			PrepareMeshModel();

			FSkinnedAssetBuildContext Context;
			Context.bIsSerializeSaving = bIsSerializeSaving;
			double CacheSeconds = 0.0;
			{
				FScopedDurationTimer Timer(CacheSeconds);
				UE::SkeletalMeshRenderData::Cache(*PlatformRenderData, TargetPlatform, this, &Context);
			}

			check(PlatformRenderData->DerivedDataKey == PlatformDerivedDataKey);

			UE_LOGF(LogChaosDeformableBase, Display,
				"[%ls] GetPlatformRenderData: built new for [%ls] in %.1f ms (key=%ls).",
				*GetName(),
				*TargetPlatform->PlatformName(),
				CacheSeconds * 1000.0,
				*FormatDDCKeyTail(PlatformDerivedDataKey));
		}

		// Insert the new platform render data after the head, preserving the head invariant.
		Swap(PlatformRenderData->NextCachedRenderData, HeadRenderData->NextCachedRenderData);
		HeadRenderData->NextCachedRenderData = TUniquePtr<FSkeletalMeshRenderData>(PlatformRenderData);
	}
	else if (PlatformRenderData == HeadRenderData)
	{
		// Verbose: this is the no-op fast path that fires for every running-platform cook save; logging at Display would spam the cook log.
		UE_LOGF(LogChaosDeformableBase, Verbose,
			"[%ls] GetPlatformRenderData: reusing running-platform head for [%ls].",
			*GetName(),
			*TargetPlatform->PlatformName());
	}
	else
	{
		UE_LOGF(LogChaosDeformableBase, Display,
			"[%ls] GetPlatformRenderData: cached hit for [%ls] (key=%ls).",
			*GetName(),
			*TargetPlatform->PlatformName(),
			*FormatDDCKeyTail(PlatformDerivedDataKey));
	}

	// Free the temporary mesh model, only needed during Cache()
	MeshModel.Reset();

	return *PlatformRenderData;
}

void UChaosDeformableAssetBase::EstablishCookedHeadKey()
{
	using namespace UE::Chaos::DeformableAssetBase::Private;
	check(GetResourceForRendering());
	// Maintain the linked-list head invariant: head holds the running-platform render data,
	// keyed so that GetPlatformSkeletalMeshRenderData()'s walk finds it for the running platform.
	if (ITargetPlatform* const RunningPlatform = GetTargetPlatformManagerRef().GetRunningTargetPlatform())
	{
		const FString Key = BuildDerivedDataKey(RunningPlatform);
		GetResourceForRendering()->DerivedDataKey = Key;
		UE_LOGF(LogChaosDeformableBase, Display,
			"[%ls] Serialize: cooked load for [%ls] (key=%ls).",
			*GetName(), *RunningPlatform->PlatformName(),
			*FormatDDCKeyTail(Key));
	}
	else
	{
		UE_LOGF(LogChaosDeformableBase, Display,
			"[%ls] Serialize: cooked load (no running platform).", *GetName());
	}
}

FSkeletalMeshRenderData* UChaosDeformableAssetBase::GetSerializeRenderData(FArchive& Ar)
{
	using namespace UE::Chaos::DeformableAssetBase::Private;
	// Refuse to cook an unbuilt asset; fail the archive instead of silently writing empty render data
	if (!IsInitialBuildDone())
	{
		UE_LOGF(LogChaosDeformableBase, Error,
			"[%ls] Serialize: refusing cooked save of unbuilt asset (no DDC entry, no source). The cook will fail for this asset.",
			*GetName());
		Ar.SetError();
		return nullptr;
	}

	// Use platform-specific render data when cooking
	constexpr bool bIsSerializeSaving = true;
	const ITargetPlatform* const ArchiveCookingTarget = Ar.CookingTarget();
	FSkeletalMeshRenderData* LocalRenderData;
	if (ArchiveCookingTarget)
	{
		LocalRenderData = &GetPlatformSkeletalMeshRenderData(ArchiveCookingTarget, bIsSerializeSaving);
	}
	else
	{
		const ITargetPlatform* const RunningPlatform = GetTargetPlatformManagerRef().GetRunningTargetPlatform();
		check(RunningPlatform);
		LocalRenderData = &GetPlatformSkeletalMeshRenderData(RunningPlatform, bIsSerializeSaving);
	}

	UE_LOGF(LogChaosDeformableBase, Display,
		"[%ls] Serialize: cooked save for [%ls] (key=%ls).",
		*GetName(),
		ArchiveCookingTarget ? *ArchiveCookingTarget->PlatformName() : TEXT("(running)"),
		*FormatDDCKeyTail(LocalRenderData->DerivedDataKey));

	return LocalRenderData;
}

void UChaosDeformableAssetBase::BeginCacheForCookedPlatformData(const ITargetPlatform* TargetPlatform)
{
	// Intentionally empty, caching is done lazily in IsCachedCookedPlatformDataLoaded
}

bool UChaosDeformableAssetBase::IsCachedCookedPlatformDataLoaded(const ITargetPlatform* TargetPlatform)
{
	// Don't touch platform render data while an async build is in flight (mirror USkeletalMesh)
	if (IsCompiling())
	{
		UE_LOGF(LogChaosDeformableBase, Verbose, "[%ls] IsCachedCookedPlatformDataLoaded: waiting on async build.", *GetName());
		return false;
	}
	// Nothing to cache without render data, e.g. after a DDC miss on an asset that can't rebuild it; the cooked save reports the error
	if (GetResourceForRendering())
	{
		constexpr bool bIsSerializeSaving = false;
		GetPlatformSkeletalMeshRenderData(TargetPlatform, bIsSerializeSaving);
	}
	return true;
}

void UChaosDeformableAssetBase::ClearAllCachedCookedPlatformData()
{
	if (GetResourceForRendering())
	{
		GetResourceForRendering()->NextCachedRenderData.Reset();
	}
	MeshModel.Reset();
	UE_LOGF(LogChaosDeformableBase, Display, "[%ls] Cleared cached cooked platform data.", *GetName());
}
#endif  // #if WITH_EDITOR

void UChaosDeformableAssetBase::CalculateBounds()
{
	FBox BoundingBox(ForceInit);
	if (FSkeletalMeshRenderData* const RenderData = GetResourceForRendering())
	{
		for (const FSkeletalMeshLODRenderData& LOD : RenderData->LODRenderData)
		{
			const FPositionVertexBuffer& PositionVertexBuffer = LOD.StaticVertexBuffers.PositionVertexBuffer;
			for (uint32 VertexIndex = 0; VertexIndex < PositionVertexBuffer.GetNumVertices(); ++VertexIndex)
			{
				BoundingBox += FVector(PositionVertexBuffer.VertexPosition(VertexIndex));
			}
		}
	}
	Bounds = FBoxSphereBounds(BoundingBox);
}

void UChaosDeformableAssetBase::SetDefaultScreenSizes(int32 FirstLODIndex)
{
	constexpr float ScreenSizeRatio = 0.5f;  // Matches the skeletal mesh auto generated LOD convention
	for (int32 LODIndex = FMath::Max(FirstLODIndex, 1); LODIndex < LODInfo.Num(); ++LODIndex)
	{
		LODInfo[LODIndex].ScreenSize.Default = LODInfo[LODIndex - 1].ScreenSize.Default * ScreenSizeRatio;
	}
}

IMPLEMENT_MODULE(FDefaultModuleImpl, ChaosDeformableBaseEngine);
