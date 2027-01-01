// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

/*=============================================================================
	SkeletalRenderPublic.h: Definitions and inline code for rendering SkeletalMeshComponent
=============================================================================*/
#pragma once

#include "CoreMinimal.h"
#include "Stats/Stats.h"
#include "ProfilingDebugging/ResourceSize.h"
#include "PackedNormal.h"
#include "RenderDeferredCleanup.h"
#include "RenderUtils.h"
#include "Engine/SkeletalMesh.h"
#include "Components/SkinnedMeshComponent.h"
#include "MeshUVChannelInfo.h"
#include "SkeletalMeshTypes.h"
#include "Rendering/SkeletalMeshRenderData.h"
#include "RenderMath.h"
#include "Async/Mutex.h"
#include "Matrix3x4.h"
#include "GPUSkinVertexFactory.h"

class FPrimitiveDrawInterface;
class FVertexFactory;
class FLocalVertexFactory;
struct FSkelMeshRenderSection;
struct FCachedGeometry;
struct FSkinningHeader;
struct FRWBuffer;
class FGPUSkinCacheEntry;
class FMeshDeformerGeometry;
class FRayTracingGeometry;
class FSkinningSceneExtensionProxy;
class FRHICommandList;
class FRDGBuilder;
namespace Nanite
{
	struct FMaterialAudit;
}

enum class ESkinVertexFactoryMode
{
	Default,
	RayTracing
};

struct FSkinWeightVertexBufferInfo
{
	FShaderResourceViewRHIRef InputWeightStreamSRV;
	FShaderResourceViewRHIRef InputWeightLookupStreamSRV;
	uint32 InputWeightIndexSize = 0;
	uint32 InputWeightStride = 0;
	uint32 MaxBoneInfluences = 0;
	GPUSkinBoneInfluenceType BoneInfluenceType = DefaultBoneInfluence;
	uint8 bUse16BitBoneIndex  : 1 = 0;
	uint8 bUse16BitBoneWeight : 1 = 0;
};

namespace UE::SkeletalRender::Settings
{
	// Returns the maximum value allowed for morph targets blend weights, configured at RenderSettings
	ENGINE_API float GetMorphTargetMaxBlendWeight();

	// Returns whether cloth renders: r.Cloth.Enable and the platform's cloth support (r.Mobile.EnableCloth on mobile)
	ENGINE_API bool IsClothEnabled(EShaderPlatform ShaderPlatform);
}

/** data for a single skinned skeletal mesh vertex */
struct FFinalSkinVertex
{
	FVector3f			Position;
	FPackedNormal	TangentX;
	FPackedNormal	TangentZ;
	float			U;
	float			V;
	FVector2D TextureCoordinates[MAX_TEXCOORDS];

	FVector3f GetTangentY() const
	{
		return FVector3f(GenerateYAxis(TangentX, TangentZ));
	};
};

enum class EPreviousBoneTransformUpdateMode
{
	None,

	UpdatePrevious,

	DuplicateCurrentToPrevious,
};

/** What the skinning cache serves for a single skeletal mesh: skinning for raster draws, and the ray tracing geometry. */
enum class ESkinningCacheEligibility : uint8
{
	None = 0,
	Raster = 1 << 0,
	RayTracing = 1 << 1,
};
ENUM_CLASS_FLAGS(ESkinningCacheEligibility);

enum class EBoneTransformAllocationMode : uint8
{
	// Transforms are allocated and sourced from the scene extension buffer.
	Scene,

	// Transforms are allocated and sourced from individual section vertex buffers in the vertex factory.
	VertexFactory
};

// Returns the globally configured bone transform allocation mode.
EBoneTransformAllocationMode GetBoneTransformAllocationMode();

enum class EBoneTransformStorageMode : uint8
{
	// Transforms are stored directly without modification on the GPU. This may require a section bone map buffer indirection on the GPU.
	Direct,

	// Transforms are stored with a built-in bone map indirection for the specific LOD.
	BoneMap
};

struct FSkinBatchVertexFactoryUserData
{
	FGPUSkinCacheEntry* SkinCacheEntry = nullptr;
	FMeshDeformerGeometry* DeformerGeometry = nullptr;
	int32 SectionIndex = -1;
};

/**
* Interface for mesh rendering data
*/

struct FSkinnedMeshSceneProxyDesc;
struct FSkinnedMeshSceneProxyDynamicData;

/**
 * Rest pose of a clothing asset's finest simulation mesh (clothing LOD 0), which Nanite cloth data maps onto. The simulation meshes of a
 * skeletal mesh's clothing assets share one triangle index space, the Nanite cloth build's: their triangles in clothing asset order, invalid
 * ones having none (see FSkeletalMeshObjectNanite::InitNaniteCloth).
 */
struct FNaniteClothSimMesh
{
	TArray<uint32> Indices;
	TArray<FVector3f> RestPositions;
	TArray<FVector3f> RestNormals;
	TBitArray<> FixedVertices;			// Kinematic vertices (max distance near 0), empty if none
	uint32 FirstVertex = 0;				// In the vertices shared by the clothing assets' simulation meshes
	bool bSmoothTransition = false;		// UClothingAssetBase::UsesSmoothTransition
	bool bDisabled = false;				// Never gets a pose (its cloth renders skinned), but keeps its place in the shared vertices

	/**
	 * Rebuilding the finest simulation LOD's pose from a coarser LOD's: step S takes clothing LOD Finest + S + 1 to Finest + S, with the
	 * clothing asset's transition data (UClothingAssetBase::GetSimulationLODTransition).
	 */
	struct FLODStep
	{
		TArray<uint32> Indices;						// Of the finer LOD, for its normals
		TArray<uint32> CoarserIndices;				// Of the coarser LOD, for its normals
		TArray<FUintVector3> CoarserVertices;		// Per finer vertex
		TArray<FVector4f> BarycentricsAndOffsets;	// Per finer vertex
		int32 NumCoarserVertices = 0;
	};
	TArray<FLODStep> LODSteps;

	/** Per skeletal mesh LOD, the number of steps from its simulation LOD to the finest one, INDEX_NONE if it can't be rebuilt. */
	TArray<int32> MeshLODNumSteps;

	bool IsValid() const
	{
		return !Indices.IsEmpty() && !RestPositions.IsEmpty() && RestPositions.Num() == RestNormals.Num();
	}

	/**
	 * Rebuilds the finest simulation LOD's positions and normals from a coarser LOD's positions, NumSteps clothing LODs coarser: P = sum(b (X + d N))
	 * per step, offsets scaled by OffsetScale (the world scale, like the Nanite cloth mapping's offsets). N are computed from the positions in
	 * the convention the transition data was built with, which the simulation's own normals don't necessarily follow.
	 */
	bool Upsample(int32 NumSteps, TConstArrayView<FVector3f> InPositions, const FVector3f& OffsetScale, TArray<FVector3f>& OutPositions, TArray<FVector3f>& OutNormals) const
	{
		if (NumSteps <= 0 || NumSteps > LODSteps.Num() || InPositions.Num() != LODSteps[NumSteps - 1].NumCoarserVertices)
		{
			return false;
		}

		OutPositions = TArray<FVector3f>(InPositions);
		ComputeNormals(OutPositions, LODSteps[NumSteps - 1].CoarserIndices, OutNormals);
		TArray<FVector3f> FinerPositions;

		for (int32 Step = NumSteps - 1; Step >= 0; --Step)
		{
			const FLODStep& LODStep = LODSteps[Step];
			if (OutPositions.Num() != LODStep.NumCoarserVertices || OutNormals.Num() != LODStep.NumCoarserVertices)
			{
				return false;
			}

			FinerPositions.SetNumUninitialized(LODStep.CoarserVertices.Num());
			for (int32 Vertex = 0; Vertex < LODStep.CoarserVertices.Num(); ++Vertex)
			{
				const FUintVector3& Coarser = LODStep.CoarserVertices[Vertex];
				const FVector4f& BaryAndOffset = LODStep.BarycentricsAndOffsets[Vertex];
				const FVector3f Offset = OffsetScale * BaryAndOffset.W;
				FinerPositions[Vertex] =
					BaryAndOffset.X * (OutPositions[Coarser.X] + Offset * OutNormals[Coarser.X]) +
					BaryAndOffset.Y * (OutPositions[Coarser.Y] + Offset * OutNormals[Coarser.Y]) +
					BaryAndOffset.Z * (OutPositions[Coarser.Z] + Offset * OutNormals[Coarser.Z]);
			}

			Swap(OutPositions, FinerPositions);
			ComputeNormals(OutPositions, LODStep.Indices, OutNormals);
		}

		return true;
	}

	/**
	 * Normals in the convention of the simulation's normals, which the Nanite cloth build and the clothing transition data use: averaged unit
	 * triangle normals (ClothingMeshUtils::ClothMeshDesc::ComputeAveragedNormals), negated like GetPointBaryAndDistWithNormals does.
	 */
	static void ComputeNormals(TConstArrayView<FVector3f> Positions, TConstArrayView<uint32> Indices, TArray<FVector3f>& OutNormals)
	{
		OutNormals.Init(FVector3f::ZeroVector, Positions.Num());
		for (int32 Index = 0; Index + 2 < Indices.Num(); Index += 3)
		{
			const uint32 I0 = Indices[Index + 0];
			const uint32 I1 = Indices[Index + 1];
			const uint32 I2 = Indices[Index + 2];
			FVector3f Normal = (Positions[I1] - Positions[I0]) ^ (Positions[I2] - Positions[I0]);
			if (Normal.Normalize())
			{
				OutNormals[I0] += Normal;
				OutNormals[I1] += Normal;
				OutNormals[I2] += Normal;
			}
		}

		for (FVector3f& Normal : OutNormals)
		{
			if (!Normal.Normalize())
			{
				Normal = -FVector3f::XAxisVector;	// ComputeAveragedNormals' fallback, negated like the normals
			}
		}
	}
};

class FSkeletalMeshObject : public FDeferredCleanupInterface
{
public:
	ENGINE_API FSkeletalMeshObject(const USkinnedMeshComponent* InMeshComponent, FSkeletalMeshRenderData* InSkelMeshRenderData, ERHIFeatureLevel::Type FeatureLevel);
	ENGINE_API FSkeletalMeshObject(const FSkinnedMeshSceneProxyDesc& InMeshDesc, FSkeletalMeshRenderData* InSkelMeshRenderData, ERHIFeatureLevel::Type FeatureLevel);

	ENGINE_API virtual ~FSkeletalMeshObject();

	/** 
	 * Initialize rendering resources for each LOD 
	 */
	virtual void InitResources(const FSkinnedMeshSceneProxyDesc& InMeshDesc) = 0;

	/** 
	 * Release rendering resources for each LOD 
	 */
	virtual void ReleaseResources() = 0;

	/**
	 * Called by the game thread for any dynamic data updates for this skel mesh object
	 * @param	LODIndex - lod level to update
	 * @param	InSkeletalMeshComponen - parent prim component doing the updating
	 * @param	ActiveMorphs - morph targets to blend with during skinning
	 */

	ENGINE_API void Update(int32 LODIndex, const USkinnedMeshComponent* InMeshComponent, const FMorphTargetWeightMap& InActiveMorphTargets, const TArray<float>& MorphTargetWeights, EPreviousBoneTransformUpdateMode PreviousBoneTransformUpdateMode, const FExternalMorphWeightData& InExternalMorphWeightData);
	virtual void Update(int32 LODIndex, const FSkinnedMeshSceneProxyDynamicData& InDynamicData, const FPrimitiveSceneProxy* InSceneProxy, const USkinnedAsset* InSkinnedAsset, const FMorphTargetWeightMap& InActiveMorphTargets, const TArray<float>& InMorphTargetWeights, EPreviousBoneTransformUpdateMode PreviousBoneTransformUpdateMode, const FExternalMorphWeightData& InExternalMorphWeightData) = 0;

	/**
	 * Called by FSkeletalMeshObject prior to GDME. This allows the GPU skin version to update bones etc now that we know we are going to render
	 * @param FrameNumber from GFrameNumber
	 */
	UE_DEPRECATED(5.5, "PreGDMECallback is no longer used")
	virtual void PreGDMECallback(FRHICommandList& RHICmdList, class FGPUSkinCache* GPUSkinCache, uint32 FrameNumber) {}

	/**
	 * @param	View - View, must not be 0, allows to cull depending on showflags (normally not needed/used in SHIPPING)
	 * @param	LODIndex - each LOD has its own vertex data
	 * @param	ChunkIdx - not used
	 * @return	vertex factory for rendering the LOD, 0 to suppress rendering
	 */
	virtual const FVertexFactory* GetSkinVertexFactory(const FSceneView* View, int32 LODIndex, int32 ChunkIdx, ESkinVertexFactoryMode VFMode = ESkinVertexFactoryMode::Default) const = 0;

	/**
     * Called by DrawStaticElements to cache mesh draw commands for skeletal meshes.
     */
	virtual const FVertexFactory* GetStaticSkinVertexFactory(int32 LODIndex, int32 ChunkIdx, ESkinVertexFactoryMode VFMode) const = 0;

	virtual const FLocalVertexFactory* GetStaticShadowVertexFactory(int32 LODIndex) const { return nullptr; }

	/** Vertex factory drawing a LOD in its reference pose, or null if the mesh object has none. */
	virtual const FLocalVertexFactory* GetReferencePoseVertexFactory(int32 LODIndex) const { return nullptr; }

	/**
	 * Stream slots of the vertex factory whose draws read the LOD's skinning cache entry: unset until it is initialized,
	 * empty when its draws load the entry per instance.
	 */
	virtual TOptional<FSkinnedGeometryVertexFactory::FStreamSlots> GetSkinningCacheStreamSlots(int32 LODIndex) const { return {}; }

	UE_DEPRECATED(5.5, "This method is no longer in use")
	virtual const FSkinBatchVertexFactoryUserData* GetVertexFactoryUserData(const int32 LODIndex, int32 ChunkIdx, ESkinVertexFactoryMode VFMode) const { return nullptr; }

	/**
	 * Returns true if this mesh performs skinning on the CPU.
	 */
	virtual bool IsCPUSkinned() const { return false; }

	/**
	 * Returns true if this mesh is an FSkeletalMeshObjectGPUSkin
	 */
	virtual bool IsGPUSkinMesh() const { return false; }

	/**
	 * Returns true if this mesh is an FSkeletalMeshObjectNanite
	 */
	virtual bool IsNaniteMesh() const { return false; }

	/**
	 * Returns a valid object if IsNaniteMesh() == true
	 */
	virtual const Nanite::FMaterialAudit* GetNaniteMaterials() const { return nullptr; }

	/** 
	 *	Get the array of component-space bone transforms. May include transforms that are inherited by follower components.
	 *	Not safe to hold this point between frames, because it exists in dynamic data passed from main thread.
	 */
	virtual TArray<FTransform>* GetComponentSpaceTransforms() const = 0;

	/** 
	 *	Get the array of refpose->local matrices
	 *	Not safe to hold this reference between frames, because it exists in dynamic data passed from main thread.
	 */
	virtual TConstArrayView<FMatrix44f> GetReferenceToLocalMatrices() const = 0;

	/**
	 *	Get the array of previous refpose->local matrices
	 *	Not safe to hold this reference between frames, because it exists in dynamic data passed from main thread.
	 */
	virtual TConstArrayView<FMatrix44f> GetPrevReferenceToLocalMatrices() const
	{
		// Not implemented
		checkNoEntry();
		return GetReferenceToLocalMatrices();
	}

	UE_DEPRECATED(5.7, "Use GetReferenceToLocalMatrices instead")
	virtual const TArray<FMatrix3x4>* GetCurrentBoneTransforms() const
	{
		checkNoEntry();
		return nullptr;
	}

	UE_DEPRECATED(5.7, "Use GetPrevReferenceToLocalMatrices instead")
	virtual const TArray<FMatrix3x4>* GetPreviousBoneTransforms() const
	{
		checkNoEntry();
		return nullptr;
	}

	struct FBoneTransforms
	{
		TConstArrayView<FMatrix44f> CurrentTransforms;
		TConstArrayView<FMatrix44f> PreviousTransforms;

		/** Current transforms for skinning the ray tracing LOD; empty when it is the rendered LOD. */
		TConstArrayView<FMatrix44f> RayTracingTransforms;

		uint32 CurrentRevisionNumber = 0;
		uint32 PreviousRevisionNumber = 0;
		uint32 FrameNumber = 0;

		EPreviousBoneTransformUpdateMode UpdateMode = EPreviousBoneTransformUpdateMode::None;
	};

	virtual FBoneTransforms GetBoneTransforms() const
	{
		return FBoneTransforms{};
	}

	struct FBoneBufferSRV
	{
		FRHIShaderResourceView* SRV = nullptr;
		uint32 Offset = 0;
	};

	/** Returns the bone buffer SRV for the given LOD / Section and frame. The offset points to the start of the section. */
	virtual FBoneBufferSRV GetSectionBoneBuffer(int32 InLODIndex, int32 InSectionIndex, bool bPreviousFrame) const
	{
		return FBoneBufferSRV{};
	}

	/** Called when creating a new scene extension proxy object. */
	virtual FSkinningSceneExtensionProxy* CreateSceneExtensionProxy(const USkinnedAsset* InSkinnedAsset, bool bAllowScaling) const { return nullptr; }

	/** Called when the scene extension updates the skinning header for the current mesh.
	 *  Updates the CPU-side SceneExtensionBoneBuffer cache synchronously. */
	virtual void UpdateSceneExtensionHeader(const FSkinningHeader& SkinningHeader, FRHIShaderResourceView* TransformDataBufferSRV) const {}

	/** Updates vertex factory uniform buffers with scene extension parameters. Runs deferred. */
	virtual void UpdateSceneExtensionUniformBuffers(FRHICommandListBase& RHICmdList, const FSkinningHeader& SkinningHeader, FRHIShaderResourceView* TransformDataBufferSRV, const FGPUSkinSceneDeformationInputs* DeformationInputs) const {}

	/** Morph target and cloth inputs of the latest update. The views stay valid until the next update. */
	struct FDeformationInputs
	{
		struct FExternalMorphs
		{
			TSharedPtr<FExternalMorphSet> MorphSet;
			TConstArrayView<float> Weights;
			bool bIsActive = false;
		};

		TConstArrayView<float> MorphTargetWeights;
		const FMorphTargetWeightMap* ActiveMorphTargets = nullptr;
		TArray<FExternalMorphs, TInlineAllocator<2>> ExternalMorphs;
		const TMap<int32, FClothSimulData>* ClothSimulData = nullptr;

		/** Nanite meshes: the simulation meshes their cloth data maps onto, by clothing asset index (in the order of their shared triangle index space). Empty for other meshes. */
		TConstArrayView<FNaniteClothSimMesh> NaniteClothSimMeshes;

		FVector3f ClothWorldScale = FVector3f::OneVector;
		float ClothBlendWeight = 0.0f;
		uint32 FrameNumber = 0;
		int32 LODIndex = INDEX_NONE;

		bool bHasChangedMorphTargets = false;
		bool bShouldBlendMorphsOnCPU = false;

		/** The update restarts motion history (EPreviousBoneTransformUpdateMode::DuplicateCurrentToPrevious): deformation of the update before must not show as velocity. */
		bool bDuplicatesCurrentToPrevious = false;
	};

	virtual void GetDeformationInputs(FDeformationInputs& OutInputs) const {}

	/** Whether Nanite cloth follows the simulation of the clothing asset (GetMeshClothingAssets index). */
	virtual bool HasNaniteCloth(int32 ClothAssetIndex) const { return false; }

	/**
	 * Makes Nanite cloth ignore the simulation of a clothing asset, so all its cloth renders skinned. For the scene proxy, when a section
	 * bound to the clothing asset can't render cloth (its material isn't used with clothing): call before the proxy is added to the scene.
	 */
	virtual void DisableNaniteCloth(int32 ClothAssetIndex) {}

	/**
	 * If we are caching geometry deformation through skin-cache/mesh-deformers or other, then this returns the currently cached geoemtry.
	 */
	virtual bool GetCachedGeometry(FRDGBuilder& GraphBuilder, FCachedGeometry& OutCachedGeometry) const { return false; }

	UE_DEPRECATED(5.6, "GetCachedGeometry now requires a GraphBuilder")
	bool GetCachedGeometry(FCachedGeometry& OutCachedGeometry) const { return false; }

	/**
	*	Will force re-evaluating which Skin Weight buffer should be used for skinning, determined by checking for any override weights or a skin weight profile being set.
	*	This prevents re-creating the vertex factories, but rather updates the bindings in place. 
	*/
	void UpdateSkinWeightBuffer(const USkinnedMeshComponent* InMeshComponent);
	virtual void UpdateSkinWeightBuffer(const TArrayView<const FSkelMeshComponentLODInfo> InLODInfo) = 0;

	/** Get the LOD to render this mesh at. */
	virtual int32 GetLOD() const = 0;

	/** Lowest LOD this MeshObject can currently draw, clamped to the streamer's resident floor. */
	int32 GetMinLOD() const
	{
		if (SkeletalMeshRenderData)
		{
			return FMath::Max<int32>(MinLODLevel, SkeletalMeshRenderData->CurrentFirstLODIdx);
		}
		return MinLODLevel;
	}

	/** 
	 *	Given a set of views, update the MinDesiredLODLevel member to indicate the minimum (ie best) LOD we would like to use to render this mesh. 
	 *	This is called from the rendering thread (PreRender) so be very careful what you read/write to.
	 * @param FrameNumber from ViewFamily.FrameNumber
	 */
	void UpdateMinDesiredLODLevel(const FSceneView* View, const FBoxSphereBounds& Bounds);

	/**
	 *	Return true if this does have valid dynamic data to render
	 */
	virtual bool HaveValidDynamicData() const = 0;

	// allow access to mesh component
	friend class FDynamicSkelMeshObjectDataGPUSkin;
	friend class FSkeletalMeshSceneProxy;
	friend class FSkeletalMeshSectionIter;

	/** @return if per-bone motion blur is enabled for this object. This includes is the system overwrites the skeletal mesh setting. */
	bool ShouldUsePerBoneMotionBlur() const { return bUsePerBoneMotionBlur; }
	
	/** Returns the mode for storing transforms on the GPU. */
	EBoneTransformStorageMode GetBoneTransformStorageMode() const
	{
		return BoneTransformStorageMode;
	}

	/** Returns the size of memory allocated by render data */
	virtual void GetResourceSizeEx(FResourceSizeEx& CumulativeResourceSize) = 0;

	/**
	 * List of sections to be rendered based on instance weight usage. Full swap of weights will render with its own sections.
	 * @return Sections to iterate over for rendering
	 */
	ENGINE_API const TArray<FSkelMeshRenderSection>& GetRenderSections(int32 InLODIndex) const;

	/**
	 * Update the hidden material section flags for an LOD entry
	 *
	 * @param InLODIndex - LOD entry to update hidden material flags for
	 * @param HiddenMaterials - array of hidden material sections
	 */
	void SetHiddenMaterials(int32 InLODIndex,const TArray<bool>& HiddenMaterials);
	
	/**
	 * Determine if the material section entry for an LOD is hidden or not
	 *
	 * @param InLODIndex - LOD entry to get hidden material flags for
	 * @param MaterialIdx - index of the material section to check
	 */
	bool IsMaterialHidden(int32 InLODIndex,int32 MaterialIdx) const;

	/**
	 * Determine if a render section is hidden, resolving FSkeletalMeshLODInfo::LODMaterialMap internally.
	 * Prefer this over IsMaterialHidden() when starting from a section index: USkinnedMeshComponent::ShowMaterialSection
	 * applies the remap before writing HiddenMaterials, so a reader that skips it tests the wrong slot at a dropped LOD.
	 *
	 * @param InLODIndex - LOD entry to get hidden material flags for
	 * @param SectionIndex - index of the render section to check
	 */
	ENGINE_API bool IsSectionHidden(int32 InLODIndex, int32 SectionIndex) const;

	/**
	 * Determine whether a render section should be present in this component's ray tracing geometry.
	 * Shared by every skinning path so they cannot drift apart on what makes a segment traceable.
	 *
	 * @param InLODIndex - LOD entry the section belongs to
	 * @param SectionIndex - index of the render section to check
	 * @param Section - the render section itself
	 */
	bool IsSectionVisibleInRayTracing(int32 InLODIndex, int32 SectionIndex, const FSkelMeshRenderSection& Section) const
	{
		return !IsSectionHidden(InLODIndex, SectionIndex) && Section.IsValid() && Section.bVisibleInRayTracing;
	}
	
	/**
	 * Initialize the array of LODInfo based on the settings of the current skel mesh component
	 */
	void InitLODInfos(const TArrayView<const FSkelMeshComponentLODInfo> InComponentLODInfo, const USkinnedAsset* InSkinnedAsset);

	/**
	 * Return the ID of the component to which the skeletal mesh object belongs to.
	 */
	inline uint32 GetComponentId() const { return ComponentId; }

	inline TStatId GetStatId() const { return StatId; }

	/** Get the skeletal mesh resource for which this mesh object was created. */
	inline FSkeletalMeshRenderData& GetSkeletalMeshRenderData() const { return *SkeletalMeshRenderData; }

	FColor GetSkinCacheVisualizationDebugColor(const FName& GPUSkinCacheVisualizationMode, uint32 SectionIndex) const;

	/** Helper function to return the asset path name, optionally joined with the LOD index if LODIndex > -1. */
	FName GetAssetPathName(int32 LODIndex = -1) const;

#if RHI_RAYTRACING
	/** Retrieve ray tracing geometry from the underlying mesh object */
	virtual FRayTracingGeometry* GetRayTracingGeometry() { return nullptr; }
	virtual const FRayTracingGeometry* GetRayTracingGeometry() const { return nullptr; }
	virtual const FRayTracingGeometry* GetStaticRayTracingGeometry() const { return nullptr; }
	virtual FRWBuffer* GetRayTracingDynamicVertexBuffer() { return nullptr; }
	virtual int32 GetRayTracingLOD() const { return GetLOD(); }

	virtual bool ShouldUseSeparateSkinCacheEntryForRayTracing() const { return GetLOD() != GetRayTracingLOD(); }
	virtual FGPUSkinCacheEntry* GetSkinCacheEntryForRayTracing() const { return ShouldUseSeparateSkinCacheEntryForRayTracing() ? SkinCacheEntryForRayTracing : SkinCacheEntry; }

	/** Request ray tracing geometry to be updated with specified LOD Vertex Buffers */
	virtual void UpdateRayTracingGeometry(FRHICommandListBase& RHICmdList, FSkeletalMeshLODRenderData& LODModel, uint32 LODIndex, TArray<FBufferRHIRef>& VertexBuffers) {}

	/** Queue ray tracing geometry update if pending */
	UE_DEPRECATED(5.6, "QueuePendingRayTracingGeometryUpdate is no longer used, but bRequiresRebuild flag on FRayTracingGeometry is used to check if ray tracing geometry needs to be updated during FRayTracingGeometry")
	void QueuePendingRayTracingGeometryUpdate(FRHICommandListBase& RHICmdList) {}
	   
#endif // RHI_RAYTRACING

	/** Called when that component transform has changed */
	virtual void SetTransform(const FMatrix& InNewLocalToWorld, uint32 FrameNumber) {};

	/** Called to notify clothing data that component transform has changed */
	virtual void RefreshClothingTransforms(const FMatrix& InNewLocalToWorld, uint32 FrameNumber) {};

	/** Setup for rendering a specific LOD entry of the component */
	struct FSkelMeshObjectLODInfo
	{
		/** Hidden Material Section Flags for rendering - That is Material Index, not Section Index  */
		TArray<bool>	HiddenMaterials;

		/** Material index per render section, with FSkeletalMeshLODInfo::LODMaterialMap already applied. */
		TArray<int32>	SectionMaterialIndices;

		/** The bounding sphere's screen size ratio threshold for this LOD, duplicated from the corresponding FSkeletalMeshLODInfo entry */
		FPerPlatformFloat ScreenSize;

		/** The hysteresis value for determining the LOD switch boundary. A non-zero value indicates that
		 *  a change from LOD0 -> LOD1 will occur at ScreenSize level, but a change from LOD1 -> LOD0 will
		 *  occur at when the object size is ScreenSize + LODHysteresis. This avoids flickering at the boundary.
		 */
		float LODHysteresis;

#if RHI_ENABLE_RESOURCE_INFO
		FName AssetPathName;
#endif
	};

	TArray<FSkelMeshObjectLODInfo> LODInfo;

	TArray<FCapsuleShape3f> ShadowCapsuleShapes;

	/** 
	 *	Lowest (best) LOD that was desired for rendering this SkeletalMesh last frame.
	 *
	 *	Note that if LOD streaming is enabled, the desired LOD is not guaranteed to be currently loaded.
	 * 
	 *	This should only ever be WRITTEN by the RENDER thread (in FSkeletalMeshProxy::PreRenderView) and READ by the GAME thread (in USkeletalMeshComponent::UpdateSkelPose).
	 */
	int32 MinDesiredLODLevel;

	/** The minimum allowed LOD level for this mesh. */
	const int32 MinLODLevel;

	/** 
	 *	High (best) DistanceFactor that was desired for rendering this SkeletalMesh last frame. Represents how big this mesh was in screen space  
	 *	This should only ever be WRITTEN by the RENDER thread (in FSkeletalMeshProxy::PreRenderView) and READ by the GAME thread (in USkeletalMeshComponent::UpdateSkelPose).
	 */
	float MaxDistanceFactor;

	/** This frames min desired LOD level. This is copied (flipped) to MinDesiredLODLevel at the beginning of the next frame. */
	int32 WorkingMinDesiredLODLevel;

	/** This frames max distance factor. This is copied (flipped) to MaxDistanceFactor at the beginning of the next frame. */
	float WorkingMaxDistanceFactor;

	/** This is set to true when we have sent our Mesh data to the rendering thread at least once as it needs to have have a datastructure created there for each MeshObject **/
	bool bHasBeenUpdatedAtLeastOnce;

#if RHI_RAYTRACING
	bool bSupportRayTracing;
	bool bHiddenMaterialVisibilityDirtyForRayTracing;
	int32 RayTracingMinLOD;
#endif

#if UE_BUILD_SHIPPING
	FName GetDebugName() const { return FName(); }
#else
	FName GetDebugName() const { return DebugName; }
	FName DebugName;
#endif // !UE_BUILD_SHIPPING

#if WITH_EDITORONLY_DATA
	/** Index of the section to preview... If set to -1, all section will be rendered */
	int32 SectionIndexPreview;
	int32 MaterialIndexPreview;

	/** The section currently selected in the Editor. Used for highlighting */
	int32 SelectedEditorSection;
	/** The Material currently selected. need to remember this index for reimporting cloth */
	int32 SelectedEditorMaterial;
#endif

	/** returns the feature level this FSkeletalMeshObject was created with */
	ERHIFeatureLevel::Type GetFeatureLevel() const
	{
		return FeatureLevel;
	}

	bool SupportsStaticRelevance() const
	{
		return bSupportsStaticRelevance;
	}

	/**
	 * Returns the display factor for the given LOD level
	 *
	 * @Param LODIndex - The LOD to get the display factor for
	 */
	float GetScreenSize(int32 LODIndex) const;

	/** Get the weight buffer either from the component LOD info or the skeletal mesh LOD render data */
	static ENGINE_API FSkinWeightVertexBuffer* GetSkinWeightVertexBuffer(FSkeletalMeshLODRenderData& LODData, const FSkelMeshComponentLODInfo* CompLODInfo);

	/** Get the color buffer either from the component LOD info or the skeletal mesh LOD render data */
	static FColorVertexBuffer* GetColorVertexBuffer(FSkeletalMeshLODRenderData& LODData, const FSkelMeshComponentLODInfo* CompLODInfo);

	/** Get the weight buffer for specific LOD index. Only needed for GPU skin cache */
	UE_DEPRECATED(5.8, "Use GetSkinWeightVertexBuffer_RenderThread instead")
	virtual const FSkinWeightVertexBuffer* GetSkinWeightVertexBuffer(int32 LODIndex) const { return nullptr; }

	/** Get the weight buffer for specific LOD index. Only needed for GPU skin cache */
	virtual FSkinWeightVertexBufferInfo GetSkinWeightVertexBuffer_RenderThread(int32 LODIndex) const
	{
		return FSkinWeightVertexBufferInfo();
	}

	/** The color buffer the mesh's skinned draws read for a LOD with vertices. Defaults to the asset's; GPU skinned mesh objects return the component override. */
	virtual const FColorVertexBuffer& GetColorVertexBuffer_RenderThread(int32 LODIndex) const
	{
		return GetSkeletalMeshRenderData().LODRenderData[LODIndex].StaticVertexBuffers.ColorVertexBuffer;
	}

	/** Get the offset in the dynamic mesh bounds buffer for the current LOD. Only needed for GPU skin cache. */
	virtual int32 GetDynamicBoundsStartOffset(int32 LODIndex) const { return -1; }

	/** Private data for the skinning scene extension. */
	mutable class FSkinningSceneExtensionPrivateData
	{
	public:
		bool IsSkinningCacheEligible(ESkinningCacheEligibility Use) const
		{
			return EnumHasAnyFlags(SkinningCacheEligibility, Use);
		}

		bool HasSceneDeformationInputs() const
		{
			return bHasSceneDeformationInputs;
		}

		bool IsRasterCacheLOD(int32 LODIndex) const
		{
			return (RasterLODMask & (1u << LODIndex)) != 0;
		}

		bool NeedsStaticMeshRebuild() const
		{
			return bNeedsStaticMeshRebuild;
		}

		/** The skinning cache's dynamic mesh bounds index for the LOD's mesh batches, or INDEX_NONE. */
		int32 GetDynamicMeshBoundsIndex(int32 LODIndex) const
		{
			const bool bHasBounds = bIsRasterCacheUsed && (FirstDynamicMeshBoundsIndex != INDEX_NONE) && IsRasterCacheLOD(LODIndex);
			return bHasBounds ? FirstDynamicMeshBoundsIndex + LODIndex : INDEX_NONE;
		}

	private:
		friend class FSkinningSceneExtension;
		friend class FInstancedSkeletalMeshObject;
		friend class FSkeletalMeshObjectGPUSkin;
		friend class FSkeletalMeshObjectNanite;

		const FSkeletalMeshObject* PreviousMeshObject = nullptr;
		int32 CachedPrimitiveIndex = INDEX_NONE;
		int32 FirstDynamicMeshBoundsIndex = INDEX_NONE;
		bool bIsRasterCacheUsed = false;
		bool bIsRasterCacheRequired = false;
		bool bHasSceneDeformationInputs = false;
		bool bNeedsStaticMeshRebuild = false;
		bool bUsesWorldPositionOffset = false;
		ESkinningCacheEligibility SkinningCacheEligibility = ESkinningCacheEligibility::None;
		uint16 RasterLODMask = 0;

	} SkinningSceneExtensionPrivateData;

	TConstArrayView<FBoneReference> GetCachedBonesToRemove(const USkinnedAsset* SkinnedAsset, int32 InLODIndex)
	{
		if (SkinnedAsset != BonesToRemoveCache.SkinnedAsset || InLODIndex != BonesToRemoveCache.LODIndex)
		{
			BonesToRemoveCache.SkinnedAsset = SkinnedAsset;
			BonesToRemoveCache.LODIndex = InLODIndex;
			BonesToRemoveCache.BonesToRemove = SkinnedAsset->GetLODInfo(InLODIndex)->BonesToRemove;
		}
		return BonesToRemoveCache.BonesToRemove;
	}

protected:
	/** The skeletal mesh resource with which to render. */
	FSkeletalMeshRenderData* SkeletalMeshRenderData;

	FGPUSkinCacheEntry* SkinCacheEntry;
	FGPUSkinCacheEntry* SkinCacheEntryForRayTracing;

	/** Used to keep track of the first call to UpdateMinDesiredLODLevel each frame. from ViewFamily.FrameNumber */
	uint32 LastFrameNumber;

	/** Guards the call to UpdateMinDesiredLODLevel */
	UE::FMutex DesiredLODLevelMutex;

	/** 
	 *	If true, per-bone motion blur is enabled for this object. This includes is the system overwrites the skeletal mesh setting.
	 */
	bool bUsePerBoneMotionBlur;

	/** If true, the skeletal mesh will take the static relevance path using cached mesh draw commands. */
	bool bSupportsStaticRelevance = false;

	EBoneTransformStorageMode BoneTransformStorageMode = EBoneTransformStorageMode::Direct;

	/** Used for dynamic stats */
	TStatId StatId;

	/** Feature level to render for. */
	ERHIFeatureLevel::Type FeatureLevel;

	/** Component ID to which belong this  mesh object  */
	uint32 ComponentId;

	FVector WorldScale = FVector::OneVector;

#if RHI_ENABLE_RESOURCE_INFO
	FName AssetPathName;
#endif

	/** Cache for bones removed at a given LOD level, used by the forward kinematic fixup. GameThread only. */
	struct
	{
		const USkinnedAsset* SkinnedAsset = nullptr;
		int32 LODIndex = -1;
		TConstArrayView<FBoneReference> BonesToRemove;
	} BonesToRemoveCache;
};
