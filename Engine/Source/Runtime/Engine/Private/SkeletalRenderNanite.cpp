// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "SkeletalRenderNanite.h"
#include "Animation/MeshDeformerInstance.h"
#include "Components/SkeletalMeshComponent.h"
#include "Components/InstancedSkinnedMeshComponent.h"
#include "RenderUtils.h"
#include "SkeletalRender.h"
#include "GPUSkinCache.h"
#include "Rendering/RenderCommandPipes.h"
#include "ShaderParameterUtils.h"
#include "SceneInterface.h"
#include "SkeletalMeshSceneProxy.h"
#include "RenderGraphUtils.h"
#include "RenderCore.h"
#include "Engine/SkinnedAssetCommon.h"
#include "Rendering/NaniteInterface.h"
#include "Rendering/NaniteResources.h"
#include "SkeletalRenderGPUSkin.h"
#include "SkinnedMeshSceneProxyDesc.h"
#include "SkinningCacheEligibility.h"
#include "ClothingAssetBase.h"
#include "Engine/SkeletalMesh.h"
#include "SkeletalMeshEngineData.h"
#include "Async/ParallelFor.h"
#include "ComponentRecreateRenderStateContext.h"
#include <algorithm>

namespace Nanite
{
	// Ray tracing traces the fallback mesh only when it doesn't trace the Nanite data.
	// Every setting read here recreates the render state when it changes, so mesh objects never hold a stale answer.
	static bool IsSkinnedFallbackMeshRayTraced()
	{
		return IsRayTracingEnabled() && !UsesNaniteRayTracingForSkinnedMeshes();
	}
}

static bool GNaniteSkinningMorphTargets = false;
static FAutoConsoleVariableRef CVarNaniteSkinningMorphTargets(
	TEXT("r.Nanite.Skinning.MorphTargets"),
	GNaniteSkinningMorphTargets,
	TEXT("Whether Nanite skinned meshes send their morph target weights to the skinning deformation inputs, which then blend the morph deltas of the mesh's render data LOD.\n")
	TEXT("Experimental: Nanite rasterization does not read the blended deltas yet.\n")
	TEXT(" 0: Disable (default)\n")
	TEXT(" 1: Enable\n"),
	FConsoleVariableDelegate::CreateLambda([](IConsoleVariable* InVariable)
	{
		FGlobalComponentRecreateRenderStateContext Context;
	}),
	ECVF_RenderThreadSafe
	);

static int32 GSkeletalMeshThrottleNaniteRayTracingUpdates = 0;
static FAutoConsoleVariableRef CVarSkeletalMeshThrottleNaniteRayTracingUpdates(
	TEXT("r.SkeletalMesh.ThrottleNaniteRayTracingUpdates"),
	GSkeletalMeshThrottleNaniteRayTracingUpdates,
	TEXT("Throttles the number of Nanite ray tracing GPU skin cache updates to N per frame (excluding required updates due to LOD changes)"),
	ECVF_RenderThreadSafe);

int32 FDynamicSkelMeshObjectDataNanite::Reset()
{
	int32 Size = sizeof(FDynamicSkelMeshObjectDataNanite);

#if !(UE_BUILD_SHIPPING || UE_BUILD_TEST)
	ComponentSpaceTransforms.Reset();
	Size += ComponentSpaceTransforms.GetAllocatedSize();
#endif

	PreviousReferenceToLocal.Reset();
	Size += PreviousReferenceToLocal.GetAllocatedSize();

	ReferenceToLocal.Reset();
	Size += ReferenceToLocal.GetAllocatedSize();

	ReferenceToLocalForRayTracing.Reset();
	Size += ReferenceToLocalForRayTracing.GetAllocatedSize();

	ClothingSimData.Reset();
	Size += ClothingSimData.GetAllocatedSize();
	ClothObjectLocalToWorld = FMatrix::Identity;
	ClothBlendWeight = 0.0f;

	ActiveMorphTargets.Reset();
	Size += ActiveMorphTargets.GetAllocatedSize();

	MorphTargetWeights.Reset();
	Size += MorphTargetWeights.GetAllocatedSize();

	ExternalMorphWeightData.Reset();
	Size += ExternalMorphWeightData.MorphSets.GetAllocatedSize();

	ExternalMorphSets.Reset();
	Size += ExternalMorphSets.GetAllocatedSize();

	return Size;
}

void FDynamicSkelMeshObjectDataNanite::Init(
	USkinnedMeshComponent* InComponent,
	FSkeletalMeshRenderData* InRenderData,
	int32 InLODIndex,
	const FMorphTargetWeightMap& InActiveMorphTargets,
	TConstArrayView<float> InMorphTargetWeights,
	EPreviousBoneTransformUpdateMode InPreviousBoneTransformUpdateMode,
	const FExternalMorphWeightData& InExternalMorphWeightData,
	FSkeletalMeshObjectNanite* InMeshObject)
{
	Init(
		FSkinnedMeshSceneProxyDynamicData(InComponent),
		InComponent->GetSkinnedAsset(),
		InRenderData,
		InLODIndex,
		InActiveMorphTargets,
		InMorphTargetWeights,
		InPreviousBoneTransformUpdateMode,
		InExternalMorphWeightData,
		InMeshObject);
}

void FDynamicSkelMeshObjectDataNanite::Init(
	const FSkinnedMeshSceneProxyDynamicData& InDynamicData,
	const USkinnedAsset* InSkinnedAsset,
	FSkeletalMeshRenderData* InRenderData,
	int32 InLODIndex,
	const FMorphTargetWeightMap& InActiveMorphTargets,
	TConstArrayView<float> InMorphTargetWeights,
	EPreviousBoneTransformUpdateMode InPreviousBoneTransformUpdateMode,
	const FExternalMorphWeightData& InExternalMorphWeightData,
	FSkeletalMeshObjectNanite* InMeshObject
)
{
	LODIndex = InLODIndex;
	PreviousBoneTransformUpdateMode = InPreviousBoneTransformUpdateMode;

#if RHI_RAYTRACING
	const bool bSkinningCacheForRayTracing = InMeshObject->SkinningSceneExtensionPrivateData.IsSkinningCacheEligible(ESkinningCacheEligibility::RayTracing);
	RayTracingLODIndex = bSkinningCacheForRayTracing
		? LODIndex
		: FMath::Clamp(FMath::Max(LODIndex, InMeshObject->RayTracingMinLOD), LODIndex, InRenderData->LODRenderData.Num() - 1);
#endif

#if !WITH_EDITOR
	// Skip storing previous Nanite bone transforms if we aren't in a Nanite raster pass that uses motion vectors.
	bNeedsBoneTransformsPrevious = InDynamicData.bDrawInGame;

	// Skip storing current Nanite bone transforms for if not visible in any Nanite raster pass or if ray tracing needs them.
	bNeedsBoneTransformsCurrent  = bNeedsBoneTransformsPrevious || InDynamicData.bCastsHiddenShadow || InDynamicData.bAffectIndirectLightingWhileHidden
#if RHI_RAYTRACING
		|| RayTracingLODIndex != LODIndex
		|| bSkinningCacheForRayTracing
#endif
		;

#else
	bNeedsBoneTransformsCurrent  = true;
	bNeedsBoneTransformsPrevious = true;
#endif

	if (InDynamicData.bUseReferenceToLocalMatrices)
	{
		if (bNeedsBoneTransformsCurrent
#if RHI_RAYTRACING
			|| LODIndex == RayTracingLODIndex
#endif
			)
		{
			ReferenceToLocal = InDynamicData.ReferenceToLocalMatrices;
		}

#if RHI_RAYTRACING
		if (RayTracingLODIndex != LODIndex)
		{
			ReferenceToLocalForRayTracing = InDynamicData.ReferenceToLocalMatrices;

			// It's possible that RayTracingLODIndex will reference bones that were unused by LODIndex. So we run an FK on unused bones in LODIndex.
			UpdateBonesRemovedByLOD(InMeshObject, ReferenceToLocalForRayTracing, InDynamicData, InSkinnedAsset, LODIndex, false);
		}
#endif

		if (bNeedsBoneTransformsPrevious)
		{
			if (PreviousBoneTransformUpdateMode == EPreviousBoneTransformUpdateMode::UpdatePrevious)
			{
				PreviousReferenceToLocal = InDynamicData.PreviousReferenceToLocalMatrices;
			}
			else if (PreviousBoneTransformUpdateMode == EPreviousBoneTransformUpdateMode::DuplicateCurrentToPrevious)
			{
				PreviousReferenceToLocal = ReferenceToLocal;
			}
		}
	}
	else
	{
#if !(UE_BUILD_SHIPPING || UE_BUILD_TEST)
		ComponentSpaceTransforms = InDynamicData.GetComponentSpaceTransforms();

		const bool bCalculateComponentSpaceTransformsFromLeader = ComponentSpaceTransforms.IsEmpty(); // This will be empty for follower components.
		TArray<FTransform>* const LeaderBoneMappedMeshComponentSpaceTransforms = bCalculateComponentSpaceTransformsFromLeader ? &ComponentSpaceTransforms : nullptr;
#else
		TArray<FTransform>* const LeaderBoneMappedMeshComponentSpaceTransforms = nullptr;
#endif

		if (bNeedsBoneTransformsCurrent || LODIndex == RayTracingLODIndex)
		{
			UpdateRefToLocalMatrices(ReferenceToLocal, InDynamicData, InSkinnedAsset, InRenderData, LODIndex, nullptr, LeaderBoneMappedMeshComponentSpaceTransforms);

			if (bNeedsBoneTransformsCurrent)
			{
				UpdateBonesRemovedByLOD(InMeshObject, ReferenceToLocal, InDynamicData, InSkinnedAsset, LODIndex, false);
			}
		}

#if RHI_RAYTRACING
		if (RayTracingLODIndex != LODIndex)
		{
			ReferenceToLocalForRayTracing = ReferenceToLocal;

			// It's possible that RayTracingLODIndex will reference bones that were unused by LODIndex. So we run an FK on unused bones in LODIndex.
			UpdateBonesRemovedByLOD(InMeshObject, ReferenceToLocalForRayTracing, InDynamicData, InSkinnedAsset, LODIndex, false);
		}
#endif

		if (bNeedsBoneTransformsPrevious)
		{
			if (PreviousBoneTransformUpdateMode == EPreviousBoneTransformUpdateMode::UpdatePrevious)
			{
				UpdatePreviousRefToLocalMatrices(PreviousReferenceToLocal, InDynamicData, InSkinnedAsset, InRenderData, LODIndex);
				UpdateBonesRemovedByLOD(InMeshObject, PreviousReferenceToLocal, InDynamicData, InSkinnedAsset, LODIndex, true);
			}
			else if (PreviousBoneTransformUpdateMode == EPreviousBoneTransformUpdateMode::DuplicateCurrentToPrevious)
			{
				PreviousReferenceToLocal = ReferenceToLocal;
			}
		}
	}

	// Nanite cloth: the cloth simulation of the update, like FDynamicSkelMeshObjectDataGPUSkin
	const IClothSimulationDataProvider* ClothProvider = InMeshObject->HasNaniteCloth() ? InDynamicData.GetClothSimulationDataProvider() : nullptr;
	if (ClothProvider)
	{
		ClothProvider->GetUpdateClothSimulationData_AnyThread(ClothingSimData, ClothObjectLocalToWorld, ClothBlendWeight);

		if (!IsSkeletalMeshClothBlendEnabled())
		{
			ClothBlendWeight = 0.0f;
		}
	}
	else
	{
		ClothingSimData.Reset();
		ClothObjectLocalToWorld = FMatrix::Identity;
		ClothBlendWeight = 0.0f;
	}

	// The morph targets the update weights, like FDynamicSkelMeshObjectDataGPUSkin
	check(ActiveMorphTargets.IsEmpty() && MorphTargetWeights.IsEmpty());
	if (InMeshObject->UsesMorphTargets())
	{
		const FSkeletalMeshLODRenderData& LOD = InRenderData->LODRenderData[LODIndex];
		const float MorphTargetMaxBlendWeight = UE::SkeletalRender::Settings::GetMorphTargetMaxBlendWeight();

		ActiveMorphTargets.Reserve(InActiveMorphTargets.Num());
		for (const TPair<int32, int32>& MorphItem : InActiveMorphTargets)
		{
			const int32 MorphIndex = MorphItem.Key;
			const int32 WeightIndex = MorphItem.Value;
			const float MorphAbsWeight = InMorphTargetWeights.IsValidIndex(WeightIndex) ? FMath::Abs(InMorphTargetWeights[WeightIndex]) : 0.0f;

			if (MorphAbsWeight >= MinMorphTargetBlendWeight && MorphAbsWeight <= MorphTargetMaxBlendWeight && LOD.HasMorphTargetData(MorphIndex))
			{
				ActiveMorphTargets.Add(MorphIndex, WeightIndex);
			}
		}

		if (!ActiveMorphTargets.IsEmpty())
		{
			MorphTargetWeights.Append(InMorphTargetWeights);
		}

	}

	if (InMeshObject->UsesExternalMorphs())
	{
		ExternalMorphWeightData = InExternalMorphWeightData;
		ExternalMorphWeightData.UpdateNumActiveMorphTargets();
		if (InDynamicData.IsValidExternalMorphSetLODIndex(InLODIndex))
		{
			ExternalMorphSets = InDynamicData.GetExternalMorphSets(InLODIndex);
		}
	}

	BoneTransformFrameNumber = InDynamicData.GetCurrentBoneTransformFrame();
	RevisionNumber = InDynamicData.GetBoneTransformRevisionNumber();
	PreviousRevisionNumber = InDynamicData.GetPreviousBoneTransformRevisionNumber();
	bRecreating = InDynamicData.IsRenderStateRecreating();
}

bool FDynamicSkelMeshObjectDataNanite::HasSameMorphTargets(const FDynamicSkelMeshObjectDataNanite& Other) const
{
	if (ActiveMorphTargets.Num() != Other.ActiveMorphTargets.Num())
	{
		return false;
	}

	for (const TPair<int32, int32>& MorphItem : ActiveMorphTargets)
	{
		const int32* OtherWeightIndex = Other.ActiveMorphTargets.Find(MorphItem.Key);
		if (OtherWeightIndex == nullptr)
		{
			return false;
		}

		if (FMath::Abs(MorphTargetWeights[MorphItem.Value] - Other.MorphTargetWeights[*OtherWeightIndex]) >= UE_SMALL_NUMBER)
		{
			return false;
		}
	}

	return true;
}

void FDynamicSkelMeshObjectDataNanite::GetResourceSizeEx(FResourceSizeEx& CumulativeResourceSize)
{
	CumulativeResourceSize.AddDedicatedSystemMemoryBytes(sizeof(*this));
	CumulativeResourceSize.AddDedicatedSystemMemoryBytes(ReferenceToLocal.GetAllocatedSize());
}

//////////////////////////////////////////////////////////////////////////

class FSkeletalMeshUpdatePacketNanite : public TSkeletalMeshUpdatePacket<FSkeletalMeshObjectNanite, FDynamicSkelMeshObjectDataNanite>
{
public:
	void Init(const FInitializer& Initializer) override;
	void Add(FSkeletalMeshObjectNanite* MeshObject, FDynamicSkelMeshObjectDataNanite* DynamicData);
	void ProcessStage_Inline(FRHICommandList& RHICmdList, UE::Tasks::FTaskEvent& TaskEvent) override;
	void ProcessStage_SkinCache(FRHICommandList& RHICmdList, UE::Tasks::FTaskEvent& TaskEvent) override;
	void ProcessStage_Upload(FRHICommandList& RHICmdList) override;
	void Free(FDynamicSkelMeshObjectDataNanite* DynamicData);

private:
	struct FDynamicDataEntry
	{
		FDynamicSkelMeshObjectDataNanite* Current = nullptr;
		FDynamicSkelMeshObjectDataNanite* Previous = nullptr;
	};

	TArray<FDynamicDataEntry, FConcurrentLinearArrayAllocator> DynamicDatas;

#if RHI_RAYTRACING
	struct FSkinCacheEntryThrottled
	{
		FSkeletalMeshObjectNanite* MeshObject;
		uint32 BoneFrameDelta;
		uint32 BoneFrameNumber;
	};

	TArray<FSkinCacheEntryThrottled, FConcurrentLinearArrayAllocator> SkinCacheRayTracingThrottled;
	TArray<FSkeletalMeshObjectNanite*, FConcurrentLinearArrayAllocator> SkinCacheRayTracing;
	bool bIsFallbackMeshRayTraced = false;
#endif
};

void FSkeletalMeshUpdatePacketNanite::Init(const FInitializer& Initializer)
{
	DynamicDatas.Reserve(Initializer.NumUpdates);
#if RHI_RAYTRACING
	bIsFallbackMeshRayTraced = Nanite::IsSkinnedFallbackMeshRayTraced();
	SkinCacheRayTracing.Reserve(Initializer.NumUpdates);

	if (GSkeletalMeshThrottleNaniteRayTracingUpdates > 0)
	{
		SkinCacheRayTracingThrottled.Reserve(Initializer.NumUpdates);
	}
#endif
}

void FSkeletalMeshUpdatePacketNanite::Add(FSkeletalMeshObjectNanite* MeshObject, FDynamicSkelMeshObjectDataNanite* DynamicData)
{
	check(DynamicData);

	const FDynamicSkelMeshObjectDataNanite* ReplacedDynamicData = MeshObject->DynamicData;
	// External morph sets update every time they are active, and once more after, like FDynamicSkelMeshObjectDataGPUSkin::IsMorphUpdateNeeded
	MeshObject->bMorphNeedsUpdate = MeshObject->bUsesMorphTargets
		&& (!ReplacedDynamicData
			|| ReplacedDynamicData->LODIndex != DynamicData->LODIndex
			|| !ReplacedDynamicData->HasSameMorphTargets(*DynamicData)
			|| DynamicData->ExternalMorphWeightData.HasActiveMorphs()
			|| ReplacedDynamicData->ExternalMorphWeightData.HasActiveMorphs());

	DynamicDatas.Emplace(FDynamicDataEntry{ DynamicData, MeshObject->PreviousDynamicData });
	MeshObject->PreviousDynamicData = MeshObject->DynamicData;
	MeshObject->DynamicData = DynamicData;

#if RHI_RAYTRACING
	if (MeshObject->bMorphNeedsUpdate)
	{
		InvalidatePathTracedOutput();
	}
#endif

#if RHI_RAYTRACING
	const bool bSkinningCacheForRayTracing = MeshObject->SkinningSceneExtensionPrivateData.IsSkinningCacheEligible(ESkinningCacheEligibility::RayTracing);
	if (bIsFallbackMeshRayTraced && !bSkinningCacheForRayTracing && IsSkinCacheForRayTracingSupported() && MeshObject->SkeletalMeshRenderData->bSupportRayTracing)
	{
		if (DynamicData->IsRequiredUpdate() || GSkeletalMeshThrottleNaniteRayTracingUpdates <= 0)
		{
			SkinCacheRayTracing.Emplace(MeshObject);
			MeshObject->LastRayTracingBoneTransformUpdate = DynamicData->BoneTransformFrameNumber;
		}
		else
		{
			SkinCacheRayTracingThrottled.Emplace(FSkinCacheEntryThrottled{ MeshObject, DynamicData->BoneTransformFrameNumber - MeshObject->LastRayTracingBoneTransformUpdate, DynamicData->BoneTransformFrameNumber });
		}
	}
#endif
}

void FSkeletalMeshUpdatePacketNanite::ProcessStage_Inline(FRHICommandList& RHICmdList, UE::Tasks::FTaskEvent& TaskEvent)
{
	if (!DynamicDatas.IsEmpty())
	{
		// On the render thread, sync the task at the end of the 'Inline' stage, as it's the final guaranteed sync point inside the scene update.
		TaskEvent.AddPrerequisites(UE::Tasks::Launch(UE_SOURCE_LOCATION, [DynamicDatas = MoveTemp(DynamicDatas)] () mutable
		{
			TRACE_CPUPROFILER_EVENT_SCOPE(ProcessNaniteDynamicDatas);

			for (FDynamicDataEntry Entry : DynamicDatas)
			{
				FDynamicSkelMeshObjectDataNanite::Release(Entry.Previous);
			}

		}, UE::Tasks::ETaskPriority::High));
	}
}

void FSkeletalMeshUpdatePacketNanite::ProcessStage_SkinCache(FRHICommandList& RHICmdList, UE::Tasks::FTaskEvent& TaskEvent)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(Nanite);

#if RHI_RAYTRACING
	if (!SkinCacheRayTracing.IsEmpty())
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(SkinCacheRayTracing);
		for (FSkeletalMeshObjectNanite* MeshObject : SkinCacheRayTracing)
		{
			MeshObject->ProcessUpdatedDynamicData(RHICmdList, GPUSkinCache);
		}
	}

	if (!SkinCacheRayTracingThrottled.IsEmpty())
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(SkinCacheRayTracingThrottled);

		if (GSkeletalMeshThrottleNaniteRayTracingUpdates > 0 && !SkinCacheRayTracingThrottled.IsEmpty())
		{
			FSkinCacheEntryThrottled* StartIt = SkinCacheRayTracingThrottled.GetData();
			FSkinCacheEntryThrottled* EndIt   = SkinCacheRayTracingThrottled.GetData() + SkinCacheRayTracingThrottled.Num();
			FSkinCacheEntryThrottled* SortIt  = SkinCacheRayTracingThrottled.GetData() + FMath::Min(GSkeletalMeshThrottleNaniteRayTracingUpdates, SkinCacheRayTracingThrottled.Num());

			std::partial_sort(StartIt, SortIt, EndIt, [] (FSkinCacheEntryThrottled A, FSkinCacheEntryThrottled B)
			{
				return A.BoneFrameDelta > B.BoneFrameDelta;
			});

			if (SkinCacheRayTracingThrottled.Num() > GSkeletalMeshThrottleNaniteRayTracingUpdates)
			{
				SkinCacheRayTracingThrottled.SetNum(GSkeletalMeshThrottleNaniteRayTracingUpdates, EAllowShrinking::No);
			}
		}

		for (FSkinCacheEntryThrottled Entry : SkinCacheRayTracingThrottled)
		{
			Entry.MeshObject->ProcessUpdatedDynamicData(RHICmdList, GPUSkinCache);
			Entry.MeshObject->LastRayTracingBoneTransformUpdate = Entry.BoneFrameNumber;
		}
	}
#endif
}

void FSkeletalMeshUpdatePacketNanite::ProcessStage_Upload(FRHICommandList& RHICmdList)
{
#if RHI_RAYTRACING
	for (FSkeletalMeshObjectNanite* MeshObject : SkinCacheRayTracing)
	{
		MeshObject->UpdateBoneData(RHICmdList);
	}

	for (FSkinCacheEntryThrottled Entry : SkinCacheRayTracingThrottled)
	{
		Entry.MeshObject->UpdateBoneData(RHICmdList);
	}
#endif
}

void FSkeletalMeshUpdatePacketNanite::Free(FDynamicSkelMeshObjectDataNanite* DynamicData)
{
	FDynamicSkelMeshObjectDataNanite::Release(DynamicData);
}

REGISTER_SKELETAL_MESH_UPDATE_BACKEND(FSkeletalMeshUpdatePacketNanite);

//////////////////////////////////////////////////////////////////////////

FSkeletalMeshObjectNanite::FSkeletalMeshObjectNanite(USkinnedMeshComponent* InComponent, FSkeletalMeshRenderData* InRenderData, ERHIFeatureLevel::Type InFeatureLevel)
	: FSkeletalMeshObjectNanite(FSkinnedMeshSceneProxyDesc(InComponent), InRenderData, InFeatureLevel)
{ }

FSkeletalMeshObjectNanite::FSkeletalMeshObjectNanite(const FSkinnedMeshSceneProxyDesc& InMeshDesc, FSkeletalMeshRenderData* InRenderData, ERHIFeatureLevel::Type InFeatureLevel)
: FSkeletalMeshObject(InMeshDesc, InRenderData, InFeatureLevel)
, DynamicData(nullptr)
{
	BoneTransformStorageMode = InRenderData->HasUnifiedBoneMap() ? EBoneTransformStorageMode::BoneMap : EBoneTransformStorageMode::Direct;
	const bool bIsFallbackMeshRayTraced = Nanite::IsSkinnedFallbackMeshRayTraced();
	SkinningSceneExtensionPrivateData.SkinningCacheEligibility = bIsFallbackMeshRayTraced ? UE::SkinningCache::GetNaniteSkeletalMeshEligibility(InMeshDesc, *InRenderData, InFeatureLevel) : ESkinningCacheEligibility::None;

#if RHI_RAYTRACING
	const bool bSkinningCacheForRayTracing = SkinningSceneExtensionPrivateData.IsSkinningCacheEligible(ESkinningCacheEligibility::RayTracing);
	FSkeletalMeshObjectNanite* PreviousMeshObject = nullptr;
	if (InMeshDesc.PreviousMeshObject && InMeshDesc.PreviousMeshObject->IsNaniteMesh())
	{
		PreviousMeshObject = (FSkeletalMeshObjectNanite*)InMeshDesc.PreviousMeshObject;

		// Don't use re-create data if the mesh or feature level changed
		if (PreviousMeshObject->SkeletalMeshRenderData != InRenderData || PreviousMeshObject->FeatureLevel != InFeatureLevel)
		{
			PreviousMeshObject = nullptr;
		}
	}

	if (bSkinningCacheForRayTracing)
	{
		SkinningSceneExtensionPrivateData.PreviousMeshObject = PreviousMeshObject;
	}
	else if (PreviousMeshObject)
	{
		// Transfer GPU skin cache from PreviousMeshObject -- needs to happen on render thread.  PreviousMeshObject is defer deleted, so it's safe to access it there.
		ENQUEUE_RENDER_COMMAND(ReleaseSkeletalMeshSkinCacheResources)(UE::RenderCommandPipe::SkeletalMesh,
			[this, PreviousMeshObject](FRHICommandList& RHICmdList)
			{
				SkinCacheEntryForRayTracing = PreviousMeshObject->SkinCacheEntryForRayTracing;

				// patch entries to point to new GPUSkin
				FGPUSkinCache::SetEntryGPUSkin(SkinCacheEntryForRayTracing, this);

				PreviousMeshObject->SkinCacheEntryForRayTracing = nullptr;
			}
		);
	}	
#endif

	for (int32 LODIndex = 0; LODIndex < InRenderData->LODRenderData.Num(); ++LODIndex)
	{
		new(LODs) FSkeletalMeshObjectLOD(InFeatureLevel, InRenderData, LODIndex);
	}

	InitResources(InMeshDesc);

	AuditMaterials(&InMeshDesc, NaniteMaterials, true /* Set material usage flags */);

	const bool bIsMaskingAllowed = Nanite::IsMaskingAllowed(InMeshDesc.GetWorld(), false /* force Nanite for masked */);

	bHasValidMaterials = NaniteMaterials.IsValid(bIsMaskingAllowed, Nanite::IsTranslucencyAllowed());

	// The build only keeps the edge length ratio of meshes it built deformation data for
	const USkeletalMesh* SkeletalMesh = Cast<USkeletalMesh>(InMeshDesc.GetSkinnedAsset());
	const Nanite::FResources* NaniteResources = InRenderData->NaniteResourcesPtr.Get();
	bSupportsNaniteDeformation = SkeletalMesh
		&& SkeletalMesh->GetSupportNaniteDeformation()
		&& NaniteResources
		&& (NaniteResources->ResourceFlags & NANITE_RESOURCE_FLAG_DEFORMATION_EDGE_RATIO_MASK) != 0u;

	InitNaniteCloth(InMeshDesc);
	InitMorphTargets();

	checkf(InMeshDesc.Scene && InMeshDesc.Scene->GetSkeletalMeshUpdater(), TEXT("Scene cannot be null when creating a SkeletalMeshObject."));
	UpdateHandle = InMeshDesc.Scene->GetSkeletalMeshUpdater()->Create(this);
}

FSkeletalMeshObjectNanite::~FSkeletalMeshObjectNanite()
{
	FDynamicSkelMeshObjectDataNanite::Release(DynamicData);
	FDynamicSkelMeshObjectDataNanite::Release(PreviousDynamicData);
	DynamicData = nullptr;
	PreviousDynamicData = nullptr;
}

void FSkeletalMeshObjectNanite::InitResources(const FSkinnedMeshSceneProxyDesc& InMeshDesc)
{
	const bool bSkinningCacheForRayTracing = SkinningSceneExtensionPrivateData.IsSkinningCacheEligible(ESkinningCacheEligibility::RayTracing);

	for (int32 LODIndex = 0; LODIndex < LODs.Num(); ++LODIndex)
	{
		FSkeletalMeshObjectLOD& LOD = LODs[LODIndex];

		// Skip LODs that have their render data stripped
		if (LOD.RenderData->LODRenderData[LODIndex].GetNumVertices() > 0)
		{
			const FSkelMeshComponentLODInfo* InitLODInfo = InMeshDesc.LODInfo.IsValidIndex(LODIndex) ? &InMeshDesc.LODInfo[LODIndex] : nullptr;
			LOD.InitResources(InitLODInfo, FeatureLevel, bSkinningCacheForRayTracing);
		}
	}

#if RHI_RAYTRACING
	if (Nanite::IsSkinnedFallbackMeshRayTraced() && bSupportRayTracing && !bSkinningCacheForRayTracing)
	{
		BeginInitResource(&RayTracingGeometry, &UE::RenderCommandPipe::SkeletalMesh);
	}
#endif
}

void FSkeletalMeshObjectNanite::ReleaseResources()
{
	UpdateHandle.Release();

	ENQUEUE_RENDER_COMMAND(FSkeletalMeshObjectNanite_ReleaseResources)(UE::RenderCommandPipe::SkeletalMesh,
		[this](FRHICommandList& RHICmdList)
	{
		for (FSkeletalMeshObjectLOD& LOD : LODs)
		{
			LOD.ReleaseResources();
		}

#if RHI_RAYTRACING
		RayTracingGeometry.ReleaseResource();
		FGPUSkinCache::Release(SkinCacheEntryForRayTracing);
#endif
	});
}

void FSkeletalMeshObjectNanite::Update(
	int32 InLODIndex,
	USkinnedMeshComponent* InComponent,
	const FMorphTargetWeightMap& InActiveMorphTargets,
	const TArray<float>& InMorphTargetWeights,
	EPreviousBoneTransformUpdateMode InPreviousBoneTransformUpdateMode,
	const FExternalMorphWeightData& InExternalMorphWeightData)
{
	if(InComponent)
	{
		Update(
			InLODIndex,
			FSkinnedMeshSceneProxyDynamicData(InComponent),
			InComponent->GetSceneProxy(),
			InComponent->GetSkinnedAsset(),
			InActiveMorphTargets,
			InMorphTargetWeights,
			InPreviousBoneTransformUpdateMode,
			InExternalMorphWeightData);
	}
}

void FSkeletalMeshObjectNanite::Update(int32 InLODIndex, const FSkinnedMeshSceneProxyDynamicData& InDynamicData, const FPrimitiveSceneProxy* InSceneProxy, const USkinnedAsset* InSkinnedAsset, const FMorphTargetWeightMap& InActiveMorphTargets, const TArray<float>& InMorphTargetWeights, EPreviousBoneTransformUpdateMode InPreviousBoneTransformUpdateMode, const FExternalMorphWeightData& InExternalMorphWeightData)
{
	FDynamicSkelMeshObjectDataNanite* DynamicDataToAssign = FDynamicSkelMeshObjectDataNanite::Acquire(InDynamicData.ComponentSpaceTransforms.Num());
	DynamicDataToAssign->Init(
		InDynamicData,
		InSkinnedAsset,
		SkeletalMeshRenderData,
		InLODIndex,
		InActiveMorphTargets,
		InMorphTargetWeights,
		InPreviousBoneTransformUpdateMode,
		InExternalMorphWeightData,
		this);

	UpdateHandle.Update(DynamicDataToAssign);
}

void FSkeletalMeshObjectNanite::ProcessUpdatedDynamicData(FRHICommandList& RHICmdList, FGPUSkinCache* GPUSkinCache)
{
	const int32 RayTracingLODIndex = DynamicData->RayTracingLODIndex;
	const TArray<FSkelMeshRenderSection>& Sections = GetRenderSections(RayTracingLODIndex);
	FSkeletalMeshObjectLOD& LOD = LODs[RayTracingLODIndex];

	const uint32 RevisionNumber = DynamicData->RevisionNumber;

	TArray<FGPUSkinCache::FProcessEntrySection, TInlineAllocator<8>> ProcessEntrySections;
	ProcessEntrySections.Reserve(Sections.Num());

	if (LOD.UnifiedBoneBuffer)
	{
		const bool bPrevious = false;
		LOD.UnifiedBoneBuffer->Allocate(RHICmdList, bPrevious);
	}

	for (int32 SectionIdx = 0; SectionIdx < Sections.Num(); SectionIdx++)
	{
		const FSkelMeshRenderSection& Section = Sections[SectionIdx];

		if (!Section.IsValid())
		{
			continue;
		}

		FGPUBaseSkinVertexFactory* VertexFactory = LOD.VertexFactories[SectionIdx].Get();
		FGPUBaseSkinVertexFactory::FShaderDataType& ShaderData = VertexFactory->GetShaderData();

		ShaderData.SetRevisionNumbers(RevisionNumber, RevisionNumber);
		ShaderData.UpdatedFrameNumber = DynamicData->BoneTransformFrameNumber;

		{
			const bool bPrevious = false;
			FVertexBufferAndSRV& BoneBuffer = ShaderData.GetBoneBufferForWriting(bPrevious);
			if (LOD.UnifiedBoneBuffer)
			{
				BoneBuffer = LOD.UnifiedBoneBuffer->GetBuffer(bPrevious);
			}
			else
			{
				ShaderData.AllocateBoneBuffer(RHICmdList, VertexFactory->GetBoneBufferSize(), BoneBuffer);
			}
		}

		ProcessEntrySections.Emplace(FGPUSkinCache::FProcessEntrySection
		{
			  .SourceVertexFactory = VertexFactory
			, .Section             = &Section
			, .SectionIndex        = SectionIdx
		});
	}

	GPUSkinCache->ProcessEntry(RHICmdList, FGPUSkinCache::FProcessEntryInputs
	{
		  .Mode                  = EGPUSkinCacheEntryMode::RayTracing
		, .Sections              = ProcessEntrySections
		, .Skin                  = this
		, .TargetVertexFactory   = LOD.PassthroughVertexFactory.Get()
		, .CurrentRevisionNumber = RevisionNumber
		, .LODIndex              = RayTracingLODIndex
		, .bRecreating           = DynamicData->bRecreating != 0

	}, SkinCacheEntryForRayTracing);
}

void FSkeletalMeshObjectNanite::UpdateBoneData(FRHICommandList& RHICmdList)
{
	const int32 RayTracingLODIndex = DynamicData->RayTracingLODIndex;
	const TArray<FSkelMeshRenderSection>& Sections = GetRenderSections(RayTracingLODIndex);
	const FName OwnerName = GetAssetPathName(RayTracingLODIndex);
	FSkeletalMeshObjectLOD& LOD = LODs[RayTracingLODIndex];

	TConstArrayView<FMatrix44f> ReferenceToLocalMatrices = DynamicData->GetReferenceToLocal();

	if (LOD.UnifiedBoneBuffer)
	{
		const bool bPrevious = false;
		LOD.UnifiedBoneBuffer->Update(RHICmdList, OwnerName, ReferenceToLocalMatrices, bPrevious);
	}
	else
	{
		for (int32 SectionIdx = 0; SectionIdx < Sections.Num(); SectionIdx++)
		{
			const FSkelMeshRenderSection& Section = Sections[SectionIdx];
			FGPUBaseSkinVertexFactory* VertexFactory = LOD.VertexFactories[SectionIdx].Get();
			FGPUBaseSkinVertexFactory::FShaderDataType& ShaderData = VertexFactory->GetShaderData();

			{
				const bool bPrevious = false;
				if (FRHIBuffer* VertexBufferRHI = ShaderData.GetBoneBufferForWriting(bPrevious).VertexBufferRHI)
				{
					ShaderData.UpdateBoneData(RHICmdList, OwnerName, ReferenceToLocalMatrices, Section.BoneMap, VertexBufferRHI);
				}
			}
		}
	}
}

//////////////////////////////////////////////////////////////////////////

const FVertexFactory* FSkeletalMeshObjectNanite::GetSkinVertexFactory(const FSceneView* View, int32 LODIndex, int32 ChunkIdx, ESkinVertexFactoryMode VFMode) const
{
	return GetStaticSkinVertexFactory(LODIndex, ChunkIdx, VFMode);
}

const FVertexFactory* FSkeletalMeshObjectNanite::GetStaticSkinVertexFactory(int32 LODIndex, int32 ChunkIdx, ESkinVertexFactoryMode VFMode) const
{
	check(LODs.IsValidIndex(LODIndex));

	const FSkeletalMeshObjectLOD& LOD = LODs[LODIndex];
	if (VFMode == ESkinVertexFactoryMode::RayTracing)
	{
		return LOD.GetRayTracingVertexFactory();
	}

	return LOD.VertexFactories.IsValidIndex(ChunkIdx) ? LOD.VertexFactories[ChunkIdx].Get() : nullptr;
}

TArray<FTransform>* FSkeletalMeshObjectNanite::GetComponentSpaceTransforms() const
{
#if !(UE_BUILD_SHIPPING || UE_BUILD_TEST)
	if (DynamicData)
	{
		return &(DynamicData->ComponentSpaceTransforms);
	}
	else
#endif
	{
		return nullptr;
	}
}

TConstArrayView<FMatrix44f> FSkeletalMeshObjectNanite::GetReferenceToLocalMatrices() const
{
	return DynamicData->ReferenceToLocal;
}

TConstArrayView<FMatrix44f> FSkeletalMeshObjectNanite::GetPrevReferenceToLocalMatrices() const
{
	if (DynamicData->bNeedsBoneTransformsPrevious)
	{
		// Too many revisions between previous / current to be useful. Fall back to current.
		if (DynamicData->RevisionNumber - DynamicData->PreviousRevisionNumber > 1)
		{
			return DynamicData->ReferenceToLocal;
		}

		if (!DynamicData->PreviousReferenceToLocal.IsEmpty())
		{
			return DynamicData->PreviousReferenceToLocal;
		}

		if (PreviousDynamicData)
		{
			return PreviousDynamicData->ReferenceToLocal;
		}
	}
	return {};
}

FSkeletalMeshObject::FBoneTransforms FSkeletalMeshObjectNanite::GetBoneTransforms() const
{
	return FBoneTransforms
	{
		  .CurrentTransforms      = GetReferenceToLocalMatrices()
		, .PreviousTransforms     = GetPrevReferenceToLocalMatrices()
		, .CurrentRevisionNumber  = DynamicData->RevisionNumber
		, .PreviousRevisionNumber = DynamicData->PreviousRevisionNumber
		, .FrameNumber            = DynamicData->BoneTransformFrameNumber
		, .UpdateMode             = DynamicData->PreviousBoneTransformUpdateMode
	};
}

FSkeletalMeshObject::FBoneBufferSRV FSkeletalMeshObjectNanite::GetSectionBoneBuffer(int32 InLODIndex, int32 InSectionIndex, bool bPreviousFrame) const
{
	FBoneBufferSRV Result;

	if (!DynamicData || !LODs.IsValidIndex(InLODIndex))
	{
		return Result;
	}

	const FSkeletalMeshObjectLOD& LOD = LODs[InLODIndex];
	if (LOD.VertexFactories.IsValidIndex(InSectionIndex) && LOD.VertexFactories[InSectionIndex])
	{
		const FGPUBaseSkinVertexFactory::FShaderDataType& ShaderData = LOD.VertexFactories[InSectionIndex]->GetShaderData();
		if (ShaderData.HasBoneBufferForReading(bPreviousFrame))
		{
			Result.SRV = ShaderData.GetBoneBufferForReading(bPreviousFrame).VertexBufferSRV;
		}
	}

	return Result;
}

// Coarser simulation LODs: the steps that rebuild the finest simulation LOD's pose (which Nanite cloth data maps onto) from the simulation LOD
// of each skeletal mesh LOD, through the clothing asset's transition data between consecutive clothing LODs.
static void InitNaniteClothLODSteps(const UClothingAssetBase& ClothingAsset, int32 NumMeshLODs, FNaniteClothSimMesh& SimMesh)
{
	const int32 FinestClothLOD = 0;	// What the Nanite cloth data maps onto

	SimMesh.MeshLODNumSteps.Init(INDEX_NONE, NumMeshLODs);
	int32 MaxSteps = 0;
	for (int32 MeshLOD = 0; MeshLOD < NumMeshLODs; ++MeshLOD)
	{
		const int32 ClothLOD = ClothingAsset.GetSimulationLODIndex(MeshLOD);
		if (ClothLOD >= FinestClothLOD)
		{
			SimMesh.MeshLODNumSteps[MeshLOD] = ClothLOD - FinestClothLOD;
			MaxSteps = FMath::Max(MaxSteps, ClothLOD - FinestClothLOD);
		}
	}

	int32 NumFinerVertices = SimMesh.RestPositions.Num();
	for (int32 Step = 0; Step < MaxSteps; ++Step)
	{
		FNaniteClothSimMesh::FLODStep LODStep;
		bool bValid = ClothingAsset.GetSimulationLODTransition(FinestClothLOD + Step, LODStep.Indices, LODStep.CoarserVertices, LODStep.BarycentricsAndOffsets,
				LODStep.NumCoarserVertices, LODStep.CoarserIndices)
			&& LODStep.CoarserVertices.Num() == NumFinerVertices
			&& (LODStep.Indices.Num() % 3) == 0
			&& (LODStep.CoarserIndices.Num() % 3) == 0;
		for (int32 Index = 0; bValid && Index < LODStep.Indices.Num(); ++Index)
		{
			bValid = LODStep.Indices[Index] < uint32(NumFinerVertices);
		}
		for (int32 Index = 0; bValid && Index < LODStep.CoarserIndices.Num(); ++Index)
		{
			bValid = LODStep.CoarserIndices[Index] < uint32(LODStep.NumCoarserVertices);
		}

		if (!bValid)
		{
			break;
		}

		if (UE_LOG_ACTIVE(LogSkeletalMesh, Verbose))
		{
			float MaxOffset = 0.0f, MaxBary = 0.0f;
			for (const FVector4f& BaryAndOffset : LODStep.BarycentricsAndOffsets)
			{
				MaxOffset = FMath::Max(MaxOffset, FMath::Abs(BaryAndOffset.W));
				MaxBary = FMath::Max3(MaxBary, FMath::Abs(BaryAndOffset.X), FMath::Max(FMath::Abs(BaryAndOffset.Y), FMath::Abs(BaryAndOffset.Z)));
			}
			UE_LOGF(LogSkeletalMesh, Verbose, "Nanite cloth: clothing LOD %d (%d vertices) on LOD %d (%d vertices): largest offset %.2f, largest barycentric %.2f.",
				FinestClothLOD + Step, NumFinerVertices, FinestClothLOD + Step + 1, LODStep.NumCoarserVertices, MaxOffset, MaxBary);
		}

		NumFinerVertices = LODStep.NumCoarserVertices;
		SimMesh.LODSteps.Add(MoveTemp(LODStep));
	}

	// Simulation LODs past a missing step can't be rebuilt: they render skinned
	for (int32& NumSteps : SimMesh.MeshLODNumSteps)
	{
		if (NumSteps > SimMesh.LODSteps.Num())
		{
			NumSteps = INDEX_NONE;
		}
	}

	// Rebuilding the finest LOD's rest pose from each coarser LOD's rest pose tells how well the transition data reproduces it
	if (UE_LOG_ACTIVE(LogSkeletalMesh, Verbose))
	{
		for (int32 MeshLOD = 0; MeshLOD < NumMeshLODs; ++MeshLOD)
		{
			const int32 NumSteps = SimMesh.MeshLODNumSteps[MeshLOD];
			if (NumSteps <= 0)
			{
				continue;
			}

			TArray<FVector3f> CoarsePositions, Positions, Normals;
			TArray<uint32> CoarseIndices;
			TArray<float> MaxDistances;
			ClothingAsset.GetClothLODSimulationMesh(ClothingAsset.GetSimulationLODIndex(MeshLOD), CoarsePositions, CoarseIndices, MaxDistances);

			if (SimMesh.Upsample(NumSteps, CoarsePositions, FVector3f::OneVector, Positions, Normals))
			{
				float MaxError = 0.0f;
				double SumError = 0.0;
				for (int32 Vertex = 0; Vertex < Positions.Num(); ++Vertex)
				{
					const float Error = FVector3f::Distance(Positions[Vertex], SimMesh.RestPositions[Vertex]);
					MaxError = FMath::Max(MaxError, Error);
					SumError += Error;
				}
				UE_LOGF(LogSkeletalMesh, Verbose, "Nanite cloth: mesh LOD %d (%d steps, %d simulated vertices): finest rest pose rebuilt with error avg %.4f max %.4f.",
					MeshLOD, NumSteps, CoarsePositions.Num(), float(SumError / FMath::Max(1, Positions.Num())), MaxError);
			}
		}
	}
}

void FSkeletalMeshObjectNanite::InitNaniteCloth(const FSkinnedMeshSceneProxyDesc& InMeshDesc)
{
	// Nanite cloth data maps onto the finest simulation meshes (clothing LOD 0) of the clothing assets bound to the skeletal mesh's LOD 0, in one
	// triangle index space: their triangles in clothing asset order, with the Nanite cloth build's rules (InitNaniteClothInput in
	// SkeletalMeshBuilder.cpp, AppendSimMesh in NaniteEncodeCloth.cpp), which these must follow. Coarser simulation LODs rebuild the finest
	// one's pose from theirs (InitNaniteClothLODSteps).
	static constexpr int32 MaxClothAssets = MAX_int8;	// The Nanite cloth build's limit

	const USkeletalMesh* SkeletalMesh = Cast<USkeletalMesh>(InMeshDesc.GetSkinnedAsset());
	if (!SkeletalMesh || !SkeletalMeshRenderData || SkeletalMeshRenderData->LODRenderData.IsEmpty() ||
		!UE::SkeletalRender::Settings::IsClothEnabled(GetFeatureLevelShaderPlatform(FeatureLevel)))
	{
		return;
	}

	const TArray<UClothingAssetBase*>& ClothingAssets = SkeletalMesh->GetPartial<FSkeletalMeshEngineData>().GetMeshClothingAssets();
	const TArray<FSkelMeshRenderSection>& Sections = SkeletalMeshRenderData->LODRenderData[0].RenderSections;
	const int32 NumAssets = FMath::Min(ClothingAssets.Num(), MaxClothAssets);

	TArray<FNaniteClothSimMesh> SimMeshes;
	SimMeshes.SetNum(NumAssets);

	uint32 NumVertices = 0;
	bool bAnyValid = false;
	for (int32 Asset = 0; Asset < NumAssets; ++Asset)
	{
		const UClothingAssetBase* ClothingAsset = ClothingAssets[Asset];
		const bool bBound = ClothingAsset && Sections.ContainsByPredicate([ClothingAsset](const FSkelMeshRenderSection& Section)
		{
			return Section.HasClothingData() && Section.ClothingData.AssetGuid == ClothingAsset->GetAssetGuid();
		});
		if (!bBound)
		{
			continue;
		}

		FNaniteClothSimMesh& SimMesh = SimMeshes[Asset];
		TArray<float> MaxDistances;
		const int32 FinestClothLOD = 0;
		ClothingAsset->GetClothLODSimulationMesh(FinestClothLOD, SimMesh.RestPositions, SimMesh.Indices, MaxDistances);

		const int32 NumAssetVertices = SimMesh.RestPositions.Num();
		bool bValidIndices = NumAssetVertices > 0 && SimMesh.Indices.Num() > 0 && (SimMesh.Indices.Num() % 3) == 0;
		for (int32 Index = 0; bValidIndices && Index < SimMesh.Indices.Num(); ++Index)
		{
			bValidIndices = SimMesh.Indices[Index] < uint32(NumAssetVertices);
		}

		if (!bValidIndices)
		{
			SimMesh = FNaniteClothSimMesh();
			continue;
		}

		SimMesh.FirstVertex = NumVertices;
		NumVertices += uint32(NumAssetVertices);

		// Rest normals as the Nanite cloth build computes them
		FNaniteClothSimMesh::ComputeNormals(SimMesh.RestPositions, SimMesh.Indices, SimMesh.RestNormals);

		// Kinematic vertices, with the threshold non-Nanite cloth uses to blend back to the skinned mesh (FPointWeightMap::IsBelowThreshold)
		if (MaxDistances.Num() == NumAssetVertices)
		{
			static constexpr float FixedMaxDistance = 0.1f;
			bool bAnyFixed = false;
			SimMesh.FixedVertices.Init(false, NumAssetVertices);
			for (int32 Index = 0; Index < NumAssetVertices; ++Index)
			{
				const bool bFixed = MaxDistances[Index] <= FixedMaxDistance;
				SimMesh.FixedVertices[Index] = bFixed;
				bAnyFixed |= bFixed;
			}
			if (!bAnyFixed)
			{
				SimMesh.FixedVertices.Empty();
			}
		}
		SimMesh.bSmoothTransition = ClothingAsset->UsesSmoothTransition(0);

		InitNaniteClothLODSteps(*ClothingAsset, SkeletalMesh->GetLODNum(), SimMesh);

		UE_LOGF(LogSkeletalMesh, Verbose, "Nanite cloth: %ls, clothing asset %d: %d simulated vertices (%d kinematic) from %u, smooth transition %d, %d coarser simulation LODs, steps per mesh LOD [%ls].",
			*SkeletalMesh->GetName(), Asset, NumAssetVertices, SimMesh.FixedVertices.CountSetBits(), SimMesh.FirstVertex, SimMesh.bSmoothTransition ? 1 : 0,
			SimMesh.LODSteps.Num(), *FString::JoinBy(SimMesh.MeshLODNumSteps, TEXT(", "), [](int32 NumSteps) { return FString::FromInt(NumSteps); }));

		bAnyValid = true;
	}

	// The shaders index the shared vertices with 24 bits (NANITE_CLOTH_MAX_VERTICES)
	static constexpr uint32 MaxVertices = 1u << 24;
	if (NumVertices > MaxVertices)
	{
		UE_LOGF(LogSkeletalMesh, Warning, "Nanite cloth: %ls has %u simulated vertices, more than %u: its cloth renders skinned.", *SkeletalMesh->GetName(), NumVertices, MaxVertices);
		return;
	}

	if (bAnyValid)
	{
		NaniteClothSimMeshes = MoveTemp(SimMeshes);
		SkinningSceneExtensionPrivateData.bHasSceneDeformationInputs = true;
	}
}

void FSkeletalMeshObjectNanite::InitMorphTargets()
{
	// The deformation inputs blend no morph targets for a mesh that has Nanite cloth.
	if (!GNaniteSkinningMorphTargets || !NaniteClothSimMeshes.IsEmpty() || !UE::SkinningCache::IsDeformationInputsSupported())
	{
		return;
	}

	// A mesh without morph targets can be given external morph sets at any time (ML Deformer)
	if (bSupportsNaniteDeformation)
	{
		bUsesMorphTargets = true;
		SkinningSceneExtensionPrivateData.bHasSceneDeformationInputs = true;
		return;
	}

	for (const FSkeletalMeshLODRenderData& LOD : SkeletalMeshRenderData->LODRenderData)
	{
		if (!LOD.MorphTargetMetadata.IsEmpty())
		{
			bUsesMorphTargets = true;
			SkinningSceneExtensionPrivateData.bHasSceneDeformationInputs = true;
			break;
		}
	}
}

void FSkeletalMeshObjectNanite::GetDeformationInputs(FDeformationInputs& OutInputs) const
{
	check(DynamicData);

	OutInputs.LODIndex = DynamicData->LODIndex;
	OutInputs.FrameNumber = DynamicData->BoneTransformFrameNumber;
	OutInputs.bHasChangedMorphTargets = bMorphNeedsUpdate;
	OutInputs.bDuplicatesCurrentToPrevious = DynamicData->PreviousBoneTransformUpdateMode == EPreviousBoneTransformUpdateMode::DuplicateCurrentToPrevious;
	OutInputs.MorphTargetWeights = {};
	OutInputs.ActiveMorphTargets = nullptr;
	OutInputs.ExternalMorphs.Reset();
	OutInputs.bShouldBlendMorphsOnCPU = !UseGPUMorphTargets(GetFeatureLevel());

	// Like the deformation inputs of GPU skinned meshes, which r.MorphTarget.Enable turns off
	static const IConsoleVariable* const CVarEnableMorphTargets = IConsoleManager::Get().FindConsoleVariable(TEXT("r.MorphTarget.Enable"));
	const bool bEnableMorphTargets = !CVarEnableMorphTargets || CVarEnableMorphTargets->GetBool();

	if (bEnableMorphTargets && !DynamicData->ActiveMorphTargets.IsEmpty())
	{
		OutInputs.MorphTargetWeights = DynamicData->MorphTargetWeights;
		OutInputs.ActiveMorphTargets = &DynamicData->ActiveMorphTargets;
	}

	// External morph sets only have GPU morph data.
	if (bEnableMorphTargets && !OutInputs.bShouldBlendMorphsOnCPU)
	{
		for (const TPair<int32, TSharedPtr<FExternalMorphSet>>& MorphSet : DynamicData->ExternalMorphSets)
		{
			const FExternalMorphSetWeights* WeightData = DynamicData->ExternalMorphWeightData.MorphSets.Find(MorphSet.Key);
			if (!WeightData)
			{
				continue;
			}

			OutInputs.ExternalMorphs.Emplace(FDeformationInputs::FExternalMorphs
			{
				  .MorphSet  = MorphSet.Value
				, .Weights   = WeightData->Weights
				, .bIsActive = WeightData->Weights.Num() == MorphSet.Value->MorphBuffers.GetNumMorphs() && WeightData->NumActiveMorphTargets > 0
			});
		}
	}

	const bool bHasCloth = HasNaniteCloth() && !DynamicData->ClothingSimData.IsEmpty() && DynamicData->ClothBlendWeight > 0.0f;
	OutInputs.ClothSimulData = bHasCloth ? &DynamicData->ClothingSimData : nullptr;
	OutInputs.NaniteClothSimMeshes = NaniteClothSimMeshes;
	OutInputs.ClothWorldScale = FVector3f(WorldScale);
	OutInputs.ClothBlendWeight = DynamicData->ClothBlendWeight;
}

int32 FSkeletalMeshObjectNanite::GetLOD() const
{
	// WorkingMinDesiredLODLevel can be a LOD that's not loaded, so need to clamp it to the first loaded LOD
	return FMath::Max<int32>(WorkingMinDesiredLODLevel, SkeletalMeshRenderData->CurrentFirstLODIdx);
}

bool FSkeletalMeshObjectNanite::HaveValidDynamicData() const
{
	return (DynamicData != nullptr);
}

void FSkeletalMeshObjectNanite::GetResourceSizeEx(FResourceSizeEx& CumulativeResourceSize)
{
	CumulativeResourceSize.AddDedicatedSystemMemoryBytes(sizeof(*this));

	if (DynamicData)
	{
		DynamicData->GetResourceSizeEx(CumulativeResourceSize);
	}

	CumulativeResourceSize.AddDedicatedSystemMemoryBytes(LODs.GetAllocatedSize());

	for (int32 Index = 0; Index < LODs.Num(); ++Index)
	{
		LODs[Index].GetResourceSizeEx(CumulativeResourceSize);
	}
}

void FSkeletalMeshObjectNanite::UpdateSkinWeightBuffer(USkinnedMeshComponent* InComponent)
{
	UpdateSkinWeightBuffer(InComponent->LODInfo);
}

void FSkeletalMeshObjectNanite::UpdateSkinWeightBuffer(const TArrayView<const FSkelMeshComponentLODInfo> InLODInfo)
{
	for (int32 LODIndex = 0; LODIndex < LODs.Num(); ++LODIndex)
	{
		FSkeletalMeshObjectLOD& LOD = LODs[LODIndex];

		// Skip LODs that have their render data stripped
		if (LOD.RenderData->LODRenderData[LODIndex].GetNumVertices() > 0)
		{
			const FSkelMeshComponentLODInfo* UpdateLODInfo = InLODInfo.IsValidIndex(LODIndex) ? &InLODInfo[LODIndex] : nullptr;
			LOD.UpdateSkinWeights(UpdateLODInfo);

			ENQUEUE_RENDER_COMMAND(UpdateSkinCacheSkinWeightBuffer)(UE::RenderCommandPipe::SkeletalMesh,
				[this, LODIndex, WeightBuffer = LOD.MeshObjectWeightBuffer](FRHICommandList& RHICmdList)
				{
					LODs[LODIndex].MeshObjectWeightBuffer_RenderThread = GetSkinWeightVertexBufferInfo(WeightBuffer);

					if (SkinCacheEntryForRayTracing)
					{
						FGPUSkinCache::UpdateSkinWeightBuffer(SkinCacheEntryForRayTracing);
					}
				});
		}
	}
}

FSkinningSceneExtensionProxy* FSkeletalMeshObjectNanite::CreateSceneExtensionProxy(const USkinnedAsset* InSkinnedAsset, bool bAllowScaling) const
{
	return new FSkinningSceneExtensionProxy(this, InSkinnedAsset, bAllowScaling);
}

void FSkeletalMeshObjectNanite::FSkeletalMeshObjectLOD::InitResources(const FSkelMeshComponentLODInfo* InLODInfo, ERHIFeatureLevel::Type InFeatureLevel, bool bSkinningCacheForRayTracing)
{
	check(RenderData);
	check(RenderData->LODRenderData.IsValidIndex(LODIndex));

	FSkeletalMeshLODRenderData& LODData = RenderData->LODRenderData[LODIndex];

	if (IsRayTracingEnabled() && bSkinningCacheForRayTracing)
	{
		MeshObjectWeightBuffer = FSkeletalMeshObject::GetSkinWeightVertexBuffer(LODData, InLODInfo);
		const FColorVertexBuffer* ColorVertexBuffer = FSkeletalMeshObject::GetColorVertexBuffer(LODData, InLODInfo);

		ENQUEUE_RENDER_COMMAND(FSkeletalMeshObjectLOD_InitSkinningCacheResources)(UE::RenderCommandPipe::SkeletalMesh,
			[this, &LODData, WeightBuffer = MeshObjectWeightBuffer, ColorVertexBuffer, InFeatureLevel](FRHICommandList& RHICmdList)
		{
			MeshObjectWeightBuffer_RenderThread = GetSkinWeightVertexBufferInfo(WeightBuffer);

			const bool bIsInstanced = false;
			SkinningCacheVertexFactory = FSkinnedGeometryVertexFactory::CreateForSkinningCache(RHICmdList, InFeatureLevel, "FSkeletalMeshObjectNaniteLODCached", LODData.StaticVertexBuffers, ColorVertexBuffer, bIsInstanced);
		});
	}
	else if (Nanite::IsSkinnedFallbackMeshRayTraced())
	{
		MeshObjectWeightBuffer = FSkeletalMeshObject::GetSkinWeightVertexBuffer(LODData, InLODInfo);

		FSkeletalMeshObjectGPUSkin::FVertexFactoryBuffers VertexBuffers;
		VertexBuffers.StaticVertexBuffers = &LODData.StaticVertexBuffers;
		VertexBuffers.ColorVertexBuffer = FSkeletalMeshObject::GetColorVertexBuffer(LODData, InLODInfo);
		VertexBuffers.SkinWeightVertexBuffer = MeshObjectWeightBuffer;
		VertexBuffers.MorphVertexBufferPool = nullptr; // MorphVertexBufferPool;
		VertexBuffers.APEXClothVertexBuffer = &LODData.ClothVertexBuffer;
		VertexBuffers.NumVertices = LODData.GetNumVertices();

		if (RenderData->HasUnifiedBoneMap())
		{
			UnifiedBoneBuffer = MakeUnique<FUnifiedBoneBuffer>(RenderData->GetUnifiedBoneMap());
		}

		ENQUEUE_RENDER_COMMAND(FSkeletalMeshObjectLOD_InitResources)(UE::RenderCommandPipe::SkeletalMesh,
			[this, &LODData, VertexBuffers = MoveTemp(VertexBuffers), InFeatureLevel](FRHICommandList& RHICmdList)
		{
			MeshObjectWeightBuffer_RenderThread = GetSkinWeightVertexBufferInfo(VertexBuffers.SkinWeightVertexBuffer);

			VertexFactories.Empty(LODData.RenderSections.Num());

			const FGPUSkinPassthroughVertexFactory::EVertexAttributeFlags VertexAttributeMask = FGPUSkinPassthroughVertexFactory::EVertexAttributeFlags::Position | FGPUSkinPassthroughVertexFactory::EVertexAttributeFlags::Tangent;
			const bool bUsedForPassthroughVertexFactory = true;
			const bool bUnifiedBoneBuffer = UnifiedBoneBuffer.IsValid();

			uint32 BoneOffset = 0;

			for (const FSkelMeshRenderSection& Section : LODData.RenderSections)
			{
				const uint32 NumBones = Section.BoneMap.Num();

				FSkeletalMeshObjectGPUSkin::CreateVertexFactory(
					RHICmdList,
					VertexFactories,
					&PassthroughVertexFactory,
					VertexBuffers,
					InFeatureLevel,
					VertexAttributeMask,
					NumBones,
					BoneOffset,
					Section.BaseVertexIndex,
					bUsedForPassthroughVertexFactory,
					bUnifiedBoneBuffer);

				BoneOffset += bUnifiedBoneBuffer ? 0 : Section.BoneMap.Num();
			}
		});
	}

	bInitialized = true;
}

const FVertexFactory* FSkeletalMeshObjectNanite::FSkeletalMeshObjectLOD::GetRayTracingVertexFactory() const
{
	if (SkinningCacheVertexFactory)
	{
		return SkinningCacheVertexFactory.Get();
	}

	return PassthroughVertexFactory.Get();
}

void FSkeletalMeshObjectNanite::FSkeletalMeshObjectLOD::ReleaseResources()
{
	bInitialized = false;

	if (SkinningCacheVertexFactory)
	{
		SkinningCacheVertexFactory->ReleaseResource();
		SkinningCacheVertexFactory.Reset();
	}

	for (auto& VertexFactory : VertexFactories)
	{
		if (VertexFactory)
		{
			VertexFactory->ReleaseResource();
		}
	}

	if (PassthroughVertexFactory)
	{
		PassthroughVertexFactory->ReleaseResource();
	}

	UnifiedBoneBuffer.Reset();
}

#if RHI_RAYTRACING
void FSkeletalMeshObjectNanite::UpdateRayTracingGeometry(FRHICommandListBase& RHICmdList, FSkeletalMeshLODRenderData& LODModel, uint32 LODIndex, TArray<FBufferRHIRef>& VertexBuffers)
{
	// TODO: Support WPO
	const bool bAnySegmentUsesWorldPositionOffset = false;

	FSkeletalMeshObjectGPUSkin::UpdateRayTracingGeometry_Internal(LODModel, LODIndex, VertexBuffers, RayTracingGeometry, bAnySegmentUsesWorldPositionOffset, this);
}
#endif

FSkinWeightVertexBufferInfo FSkeletalMeshObjectNanite::GetSkinWeightVertexBuffer_RenderThread(int32 LODIndex) const
{
	check(LODs.IsValidIndex(LODIndex));
	return LODs[LODIndex].MeshObjectWeightBuffer_RenderThread;
}

void FSkeletalMeshObjectNanite::FSkeletalMeshObjectLOD::GetResourceSizeEx(FResourceSizeEx& CumulativeResourceSize)
{
}

void FSkeletalMeshObjectNanite::FSkeletalMeshObjectLOD::UpdateSkinWeights(const FSkelMeshComponentLODInfo* InLODInfo)
{
	check(RenderData);
	check(RenderData->LODRenderData.IsValidIndex(LODIndex));

	FSkeletalMeshLODRenderData& LODData = RenderData->LODRenderData[LODIndex];
	MeshObjectWeightBuffer = FSkeletalMeshObject::GetSkinWeightVertexBuffer(LODData, InLODInfo);
}
