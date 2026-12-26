// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreMinimal.h"
#include "ProfilingDebugging/ResourceSize.h"
#include "RenderResource.h"
#include "RayTracingGeometry.h"
#include "ShaderParameters.h"
#include "Components/ExternalMorphSet.h"
#include "Components/SkinnedMeshComponent.h"
#include "GlobalShader.h"
#include "SkeletalMeshUpdater.h"
#include "SkeletalRenderPublic.h"
#include "ClothingSystemRuntimeTypes.h"
#include "Rendering/SkeletalMeshRenderData.h"
#include "Rendering/SkeletalMeshLODRenderData.h"
#include "Animation/MeshDeformerGeometry.h"
#include "NaniteSceneProxy.h"
#include "InstancedSkeletalMeshObject.h"
#include "SkinnedGeometryVertexFactory.h"

class FPrimitiveDrawInterface;
class FSkeletalMeshObjectNanite;

/** 
* Stores the updated matrices needed to skin the verts.
* Created by the game thread and sent to the rendering thread as an update 
*/
class FDynamicSkelMeshObjectDataNanite final : public TPooledSkeletalMeshDynamicData<FDynamicSkelMeshObjectDataNanite>
{
	friend class TSkeletalMeshDynamicDataPool<FDynamicSkelMeshObjectDataNanite>;
	int32 Reset();

public:
	void Init(
		USkinnedMeshComponent* InComponent,
		FSkeletalMeshRenderData* InRenderData,
		int32 InLODIndex,
		const FMorphTargetWeightMap& InActiveMorphTargets,
		TConstArrayView<float> InMorphTargetWeights,
		EPreviousBoneTransformUpdateMode InPreviousBoneTransformUpdateMode,
		const FExternalMorphWeightData& InExternalMorphWeightData,
		FSkeletalMeshObjectNanite* InMeshObject);

	void Init(
		const FSkinnedMeshSceneProxyDynamicData& InDynamicData,
		const USkinnedAsset* InSkinnedAsset,
		FSkeletalMeshRenderData* InRenderData,
		int32 InLODIndex,
		const FMorphTargetWeightMap& InActiveMorphTargets,
		TConstArrayView<float> InMorphTargetWeights,
		EPreviousBoneTransformUpdateMode InPreviousBoneTransformUpdateMode,
		const FExternalMorphWeightData& InExternalMorphWeightData,
		FSkeletalMeshObjectNanite* InMeshObject);

	/** Whether the other update weights the same morph targets by the same amounts. */
	bool HasSameMorphTargets(const FDynamicSkelMeshObjectDataNanite& Other) const;

	// Current reference pose to local space transforms
	TArray<FMatrix44f> ReferenceToLocal;
	TArray<FMatrix44f> ReferenceToLocalForRayTracing;
	TArray<FMatrix44f> PreviousReferenceToLocal;

	TConstArrayView<FMatrix44f> GetReferenceToLocal() const
	{
		return RayTracingLODIndex != LODIndex ? ReferenceToLocalForRayTracing : ReferenceToLocal;
	}

	bool IsRequiredUpdate() const
	{
		return PreviousBoneTransformUpdateMode != EPreviousBoneTransformUpdateMode::None;
	}

#if !(UE_BUILD_SHIPPING || UE_BUILD_TEST)
	// Component space bone transforms
	TArray<FTransform> ComponentSpaceTransforms;
#endif

	/** Cloth simulation of the update, by clothing asset index; empty without Nanite cloth. */
	TMap<int32, FClothSimulData> ClothingSimData;
	FMatrix ClothObjectLocalToWorld = FMatrix::Identity;
	float ClothBlendWeight = 0.0f;

	/** Morph targets of the update that are weighted and have data on the LOD, by morph index; empty unless the mesh object uses morph targets. */
	FMorphTargetWeightMap ActiveMorphTargets;
	/** All morph target weights of the update; empty unless a morph target is active. */
	TArray<float> MorphTargetWeights;

	/** The external morph sets of the LOD and their weights in the update, like FDynamicSkelMeshObjectDataGPUSkin; empty unless the mesh object uses morph targets. */
	FExternalMorphWeightData ExternalMorphWeightData;
	FExternalMorphSets ExternalMorphSets;

	uint32 BoneTransformFrameNumber;
	uint32 RevisionNumber;
	uint32 PreviousRevisionNumber;
	EPreviousBoneTransformUpdateMode PreviousBoneTransformUpdateMode;
	uint8 bRecreating : 1;
	uint8 bNeedsBoneTransformsCurrent : 1;
	uint8 bNeedsBoneTransformsPrevious : 1;

	// Current LOD for bones being updated
	int32 RayTracingLODIndex;

	// Returns the size of memory allocated by render data
	void GetResourceSizeEx(FResourceSizeEx& CumulativeResourceSize);
};

class FSkeletalMeshObjectNanite final : public FSkeletalMeshObject
{
public:
	FSkeletalMeshObjectNanite(USkinnedMeshComponent* InComponent, FSkeletalMeshRenderData* InRenderData, ERHIFeatureLevel::Type InFeatureLevel);
	FSkeletalMeshObjectNanite(const FSkinnedMeshSceneProxyDesc& InMeshComponent, FSkeletalMeshRenderData* InSkelMeshRenderData, ERHIFeatureLevel::Type InFeatureLevel);
	virtual ~FSkeletalMeshObjectNanite();

	virtual void InitResources(const FSkinnedMeshSceneProxyDesc& InMeshDesc) override;
	virtual void ReleaseResources() override;
	
	void Update(
		int32 LODIndex,
		USkinnedMeshComponent* InComponent,
		const FMorphTargetWeightMap& InActiveMorphTargets,
		const TArray<float>& MorphTargetWeights,
		EPreviousBoneTransformUpdateMode PreviousBoneTransformUpdateMode,
		const FExternalMorphWeightData& InExternalMorphWeightData);
	
	virtual void Update(int32 LODIndex, const FSkinnedMeshSceneProxyDynamicData& InSkeletalMeshDynamicData, const FPrimitiveSceneProxy* InSceneProxy, const USkinnedAsset* InSkinnedAsset, const FMorphTargetWeightMap& InActiveMorphTargets, const TArray<float>& InMorphTargetWeights, EPreviousBoneTransformUpdateMode PreviousBoneTransformUpdateMode, const FExternalMorphWeightData& InExternalMorphWeightData) override;

	virtual FSkinningSceneExtensionProxy* CreateSceneExtensionProxy(const USkinnedAsset* InSkinnedAsset, bool bAllowScaling) const override;

	virtual const FVertexFactory* GetSkinVertexFactory(const FSceneView* View, int32 LODIndex, int32 ChunkIdx, ESkinVertexFactoryMode VFMode = ESkinVertexFactoryMode::Default) const override;
	virtual const FVertexFactory* GetStaticSkinVertexFactory(int32 LODIndex, int32 ChunkIdx, ESkinVertexFactoryMode VFMode = ESkinVertexFactoryMode::Default) const override;
	virtual TArray<FTransform>* GetComponentSpaceTransforms() const override;
	virtual TConstArrayView<FMatrix44f> GetReferenceToLocalMatrices() const override;
	virtual TConstArrayView<FMatrix44f> GetPrevReferenceToLocalMatrices() const override;
	FBoneTransforms GetBoneTransforms() const override;
	FBoneBufferSRV GetSectionBoneBuffer(int32 InLODIndex, int32 InSectionIndex, bool bPreviousFrame) const override;

	virtual int32 GetLOD() const override;

	virtual bool HaveValidDynamicData() const override;

	virtual void GetResourceSizeEx(FResourceSizeEx& CumulativeResourceSize) override;

	void UpdateSkinWeightBuffer(USkinnedMeshComponent* InMeshComponent);
	virtual void UpdateSkinWeightBuffer(const TArrayView<const FSkelMeshComponentLODInfo> InLODInfo) override;

	virtual bool IsNaniteMesh() const override { return true; }
	virtual const Nanite::FMaterialAudit* GetNaniteMaterials() const override { return &NaniteMaterials; }

	virtual FSkinWeightVertexBufferInfo GetSkinWeightVertexBuffer_RenderThread(int32 LODIndex) const override;

	virtual void GetDeformationInputs(FDeformationInputs& OutInputs) const override;

	/** Whether the mesh has clothing assets whose simulation its Nanite cloth data maps onto. */
	bool HasNaniteCloth() const
	{
		return NaniteClothSimMeshes.ContainsByPredicate([](const FNaniteClothSimMesh& SimMesh) { return SimMesh.IsValid() && !SimMesh.bDisabled; });
	}

	virtual bool HasNaniteCloth(int32 ClothAssetIndex) const override
	{
		return NaniteClothSimMeshes.IsValidIndex(ClothAssetIndex) && NaniteClothSimMeshes[ClothAssetIndex].IsValid() && !NaniteClothSimMeshes[ClothAssetIndex].bDisabled;
	}

	virtual void DisableNaniteCloth(int32 ClothAssetIndex) override
	{
		if (NaniteClothSimMeshes.IsValidIndex(ClothAssetIndex))
		{
			NaniteClothSimMeshes[ClothAssetIndex].bDisabled = true;
		}
	}

	/** Whether updates carry morph target weights for the skinning deformation inputs to blend. */
	bool UsesMorphTargets() const
	{
		return bUsesMorphTargets;
	}

	/**
	 * Whether updates also carry external morph sets (ML Deformer). They can move any triangle of the mesh, so only a mesh whose Nanite
	 * data was built for that takes them: one built for its own morph targets only had the UVs of the triangles those move checked.
	 */
	bool UsesExternalMorphs() const
	{
		return bUsesMorphTargets && bSupportsNaniteDeformation;
	}

#if RHI_RAYTRACING	
	FRayTracingGeometry RayTracingGeometry;
	
	virtual void UpdateRayTracingGeometry(FRHICommandListBase& RHICmdList, FSkeletalMeshLODRenderData& LODModel, uint32 LODIndex, TArray<FBufferRHIRef>& VertexBuffers) override;
	
	// GetRayTracingGeometry()->IsInitialized() is checked as a workaround for UE-92634. FSkeletalMeshSceneProxy's resources may have already been released, but proxy has not removed yet)
	FRayTracingGeometry* GetRayTracingGeometry() override { return RayTracingGeometry.HasValidInitializer() && RayTracingGeometry.IsInitialized() ? & RayTracingGeometry : nullptr; }
	const FRayTracingGeometry* GetRayTracingGeometry() const override { return RayTracingGeometry.HasValidInitializer() && RayTracingGeometry.IsInitialized() ? & RayTracingGeometry : nullptr; }

	virtual int32 GetRayTracingLOD() const override
	{
		if (DynamicData)
		{
			return DynamicData->RayTracingLODIndex;
		}
		else
		{
			return 0;
		}
	}
#endif

	inline bool HasValidMaterials() const
	{
		return bHasValidMaterials;
	}

private:
	FDynamicSkelMeshObjectDataNanite* DynamicData = nullptr;
	FDynamicSkelMeshObjectDataNanite* PreviousDynamicData = nullptr;

	void ProcessUpdatedDynamicData(FRHICommandList& RHICmdList, FGPUSkinCache* GPUSkinCache);
	void UpdateBoneData(FRHICommandList& RHICmdList);
	void InitNaniteCloth(const FSkinnedMeshSceneProxyDesc& InMeshDesc);
	void InitMorphTargets();

	/** Whether updates carry morph target weights for the skinning deformation inputs to blend. Decided when the mesh object is created. */
	bool bUsesMorphTargets = false;
	/** USkeletalMesh::GetSupportNaniteDeformation of the mesh, and its Nanite data built with deformation data. */
	bool bSupportsNaniteDeformation = false;
	/** Whether the latest update changed the LOD or the morph target weights. */
	bool bMorphNeedsUpdate = false;

	struct FSkeletalMeshObjectLOD
	{
		FSkeletalMeshRenderData* RenderData;
		int32 LODIndex;
		bool bInitialized;
		
		// Needed for skin cache update for ray tracing
		TArray<TUniquePtr<FGPUBaseSkinVertexFactory>> VertexFactories;
		TUniquePtr<FGPUSkinPassthroughVertexFactory> PassthroughVertexFactory;
		TUniquePtr<FUnifiedBoneBuffer> UnifiedBoneBuffer;
		TUniquePtr<FSkinnedGeometryVertexFactory> SkinningCacheVertexFactory;

		FSkinWeightVertexBuffer* MeshObjectWeightBuffer = nullptr;
		FSkinWeightVertexBufferInfo MeshObjectWeightBuffer_RenderThread;

		FSkeletalMeshObjectLOD(ERHIFeatureLevel::Type InFeatureLevel, FSkeletalMeshRenderData* InRenderData, int32 InLOD)
		: RenderData(InRenderData)
		, LODIndex(InLOD)
		, bInitialized(false)
		{
		}

		void InitResources(const FSkelMeshComponentLODInfo* LODInfo, ERHIFeatureLevel::Type FeatureLevel, bool bSkinningCacheForRayTracing);
		const FVertexFactory* GetRayTracingVertexFactory() const;
		void ReleaseResources();
		void GetResourceSizeEx(FResourceSizeEx& CumulativeResourceSize);
		void UpdateSkinWeights(const FSkelMeshComponentLODInfo* LODInfo);
	};

	TArray<FSkeletalMeshObjectLOD> LODs;

	FSkeletalMeshUpdateHandle UpdateHandle;

	Nanite::FMaterialAudit NaniteMaterials;

	/** By clothing asset index; empty when the mesh has no clothing assets or cloth doesn't render. Immutable after construction. */
	TArray<FNaniteClothSimMesh> NaniteClothSimMeshes;

	bool bHasValidMaterials = false;
	uint32 LastRayTracingBoneTransformUpdate = INDEX_NONE;

	friend class FSkeletalMeshUpdatePacketNanite;
};