// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

/*=============================================================================
	ScenePrivate.h: Private scene manager definitions.
=============================================================================*/

#pragma once

#include "Containers/ContainersFwd.h"
#include "Containers/Set.h"
#include "Containers/Map.h"
#include "Containers/BitArray.h"
#include "Containers/SparseArray.h"
#include "Containers/SetUtilities.h"
#include "Containers/UnrealString.h"
#include "Containers/Queue.h"
#include "Templates/SharedPointerFwd.h"
#include "Templates/RefCounting.h"
#include "Async/TaskGraphFwd.h"
#include "RenderResource.h"
#include "RHIFwd.h"
#include "RHIFeatureLevel.h"
#include "RHIUtilities.h"
#include "Math/MathFwd.h"
#include "Math/DoubleFloat.h"
#include "Math/SHMath.h"
#include "Math/Float16Color.h"
#include "Math/Color.h"
#include "ShaderParameterMacros.h"
#include "UObject/ObjectPtr.h"
#include "RenderTransform.h"
#include "UnifiedBuffer.h"
#include "RenderGraphFwd.h"
#include "RenderGraphResources.h"
#include "TextureLayout3d.h"
#include "SceneRenderingAllocator.h"
#include "SceneUpdateCommandQueue.h"
#include "SceneManagement.h"
#include "SceneRendering.h"
#include "ProfilingDebugging/RealtimeGPUProfiler.h"
#include "PrecomputedVolumetricLightmap.h"
#include "PrimitiveSceneProxy.h"
#include "LightSceneInfo.h"

#include "RenderGraphUtils.h"
#include "UObject/NameTypes.h"
#include "Tasks/Task.h"
#include "SceneInterface.h"
#include "MeshPassProcessor.h"
#include "Nanite/NaniteShared.h"
#include "Nanite/NaniteVisibility.h"
#include "ScenePrivateBase.h"
#include "PrimitiveComponentId.h"
#include "RayTracingGeometryManagerTypes.h"
#include "Experimental/Containers/RobinHoodHashTable.h"
#include "DepthRendering.h"
#include "RHIResources.h"
#include "Templates/Atomic.h"
#if RHI_RAYTRACING
#include "RayTracing/RayTracingInstanceMask.h"
#include "RayTracing/RayTracingScene.h"
#include "RayTracing/RayTracingShaderBindingTable.h"
#endif
#include "OIT/OIT.h"
#include "GPUScene.h"
#include "RayTracingMeshDrawCommands.h"
#include "TextureLayout.h"
#include "PrimitiveSceneInfo.h"
#include "LightFunctionAtlas.h"
#include "SpanAllocator.h"
#include "SceneExtensions.h"
#include "VirtualTextureEnum.h"
#include "ProfilingDebugging/CsvProfiler.h"
#include "PathTracingOutputInvalidateReason.h"
#include "PrimitiveDirtyState.h"
#include "ScenePrimitiveUpdates.h"
#include "MaterialDomain.h"
#include "PooledRenderTarget.h"
#include "RHIGPUReadback.h"
#include <atomic>

class FRHICommandListBase;
struct IPooledRenderTarget;
class FReflectionCaptureProxy;
struct FGuid;
class UReflectionCaptureComponent;
class FReflectionCaptureShaderData;
class FMobileReflectionCaptureShaderData;
class ASceneCaptureCube;
class FScene;
struct FHairStrandsInstance;
struct FHairTransientResources;
class FPrecomputedVolumetricLightmap;
class FPrecomputedVolumetricLightmapData;
class FPrimitiveSceneInfo;
class FDistanceFieldVolumeData;
class FRHIGPUBufferReadback;
class FDistanceFieldObjectBuffers;
class FGlobalShaderMap;
struct FSceneRenderUpdateInputs;
class FSceneRenderer;
class FRendererModule;
class FViewInfo;
class FRHITexture;
struct FHLODSceneNodeVisibilityState;
class FSceneViewState;
class FRenderTarget;
class FLumenSceneData;
class FMobileDirectionalLightShaderParameters;
class FMobileReflectionCaptureShaderParameters;
class FPrecomputedLightVolume;
namespace UE::Tasks
{
	class FTaskEvent;
}

/* Forward declarations for FScene */

class UWorld;
class FFXSystemInterface;
class FPrimitiveSceneProxy;
class FSkyLightSceneProxy;
class FLightSceneInfo;
class FPlanarReflectionSceneProxy;
class UPlanarReflectionComponent;
class FRayTracingPipelineState;
class FStaticMeshBatch;
class FSkyAtmosphereRenderSceneInfo;
class FSkyAtmosphereSceneProxy;
class FVolumetricCloudRenderSceneInfo;
class FLocalFogVolumeSceneProxy;
class FSparseVolumeTextureViewerSceneProxy;
class FPhysicsFieldSceneProxy;
class FWindSourceSceneProxy;
class UWindDirectionalSourceComponent;
class UStaticMesh;
class FVertexFactory;
class FPrecomputedVisibilityHandler;
class FGPUSkinCache;
class FSkeletalMeshUpdater;
class IComputeTaskWorker;
class FRuntimeVirtualTextureSceneProxy;
class FRayTracingDynamicGeometryUpdateManager;
struct FViewSceneChangeSet;
class UPrimitiveComponent;
struct FPrimitiveSceneDesc;
class ULightComponent;
class UDecalComponent;
class USceneCaptureComponent2D;
class USceneCaptureComponentCube;
class USkyLightComponent;
class UTextureCube;
class FTexture;
class FFloat16Color;
struct FLinearColor;
class URuntimeVirtualTextureComponent;
class FLightSceneProxy;
struct FLightRenderParameters;
class FRectLightSceneProxy;
class IAnimBankTransformProvider;
class IAnimRuntimeTransformProvider;
class IAnimSequenceTransformProvider;
class FRHIUniformBuffer;
class FMaterialParameterCollectionInstanceResource;
class FVirtualShadowMapArrayCacheManager;
class AWorldSettings;
class FCachedShadowMapData;
class FSceneViewFamily;
class FInstanceCullingOcclusionQueryRenderer;
class FGPUSceneWriteDelegate;
class FReflectionCaptureData;
class ISceneRenderBuilder;
class FViewFamilyRenderInputs;
class FInstanceCullingManager;
struct FPrimitiveUniformShaderParametersBuilder;
class FOutputDevice;
struct FCustomPrimitiveData;
class FArchive;
class FRHICommandListImmediate;
struct FCustomRenderPassRendererInput;
class FSceneExtensionsUpdaters;
class FScenePreUpdateChangeSet;
class FScenePostUpdateChangeSet;
class FScenePrimitiveDataRenderer;
class FSceneDataImpl;
class FLegacySceneProxyFactory;

/** Extern GPU stats (used in multiple modules) **/
DECLARE_GPU_STAT_NAMED_EXTERN(ShadowProjection, TEXT("Shadow Projection"));
DECLARE_GPU_STAT_NAMED_EXTERN(ReflectionEnvironment, TEXT("Reflection Environment"));

/**
 * Flags that affect how primitives are occlusion culled.
 */
namespace EOcclusionFlags
{
	enum Type
	{
		/** No flags. */
		None = 0x0,
		/** Indicates the primitive can be occluded. */
		CanBeOccluded = 0x1,
		/** Allow the primitive to be batched with others to determine occlusion. */
		AllowApproximateOcclusion = 0x4,
		/** Indicates the primitive has a valid ID for precomputed visibility. */
		HasPrecomputedVisibility = 0x8,
		/** Indicates the primitive supports subprimitive occlusion queries. */
		HasSubprimitiveQueries = 0x10,
		/** Indicates that the primitive is forced hidden and does not need to be occlusion tested. */
		IsForceHidden = 0x20,
		/** Indicates the primitive can be hidden from the main pass in views where runtime virtual textures hide primitives.*/
		CanBeHiddenByRuntimeVirtualTexture = 0x40,
	};
};

#if WITH_EDITOR
// Reserved values for the stencil buffer that carry specific meaning
namespace EEditorSelectionStencilValues
{
	enum Type : int32
	{
		NotSelected = 0,
		BSP = 1, // The outlines of all BSPs should be merged
		VisualizeLevelInstances = 2,
		Nanite = 3, // Nanite can use only a single value

		COUNT,
	};
}

#endif //WITH_EDITOR

class FPersistentUniformBuffers
{
public:
	FPersistentUniformBuffers() = default;

	void Initialize();
	void Clear();


	/** Mobile Directional Lighting uniform buffers, one for each lighting channel 
	  * The first is used for primitives with no lighting channels set.
	  */
	TUniformBufferRef<FMobileDirectionalLightShaderParameters> MobileDirectionalLightUniformBuffers[NUM_LIGHTING_CHANNELS+1];
	TUniformBufferRef<FMobileReflectionCaptureShaderParameters> MobileSkyReflectionUniformBuffer;
};

#if RHI_RAYTRACING

enum class ERayTracingType : uint8;

#endif

/**
 * Describes the light additions to the scene. Removed lights are the LightSceneData OnlyDeleted filter.
 */
struct FLightSceneChangeSet
{
	// IDs of all lights added to the scene, only available after all lights are added to the scene, may contain the same ID's as removed, as they may be reused.
	TConstArrayView<SceneData::FLightId> AddedLightIds;
	int32 PreUpdateMaxIndex = 0;
	int32 PostUpdateMaxIndex = 0;
};

struct FViewSceneChangeSet
{
	TConstArrayView<FViewInfo*> Views;
	TArray<FPersistentViewId, SceneRenderingAllocator> AddedViewIds;
	TArray<FPersistentViewId> RemovedViewIds;
	FGameTime CurrentTime;
	bool bIsRequiresDebugMaterialChanged = false;
};

/** Settings that mesh pass processors cache mesh draw commands and precache PSOs with, derived from console variables. */
struct FMeshPassSettings
{
	EDepthDrawingMode EarlyZPassMode = DDM_None;
	bool bEarlyZPassMovable = false;
	FExclusiveDepthStencil::Type DefaultBasePassDepthStencilAccess = FExclusiveDepthStencil::DepthNop_StencilNop;
	bool bCacheVelocityForMobileAA = false;
	/** Not read by the processors: PSO precaching collects render targets with this sample count, so a change has to collect again. */
	uint32 NumMSAASamples = 1;

	/** Derives the settings from the current console variables. */
	static FMeshPassSettings Compute(EShaderPlatform ShaderPlatform, ERHIFeatureLevel::Type FeatureLevel);

	bool operator==(const FMeshPassSettings& Other) const = default;
};

/** 
 * Renderer scene which is private to the renderer module.
 * Ordinarily this is the renderer version of a UWorld, but an FScene can be created for previewing in editors which don't have a UWorld as well.
 * The scene stores renderer state that is independent of any view or frame, with the primary actions being adding and removing of primitives and lights.
 */
class FScene : public FSceneInterface
{
public:

	/** An optional world associated with the scene. */
	UWorld* World;

	/** An optional FX system associated with the scene. */
	class FFXSystemInterface* FXSystem;

	/** List of view states associated with the scene. */
	TArray<FSceneViewState*> ViewStates;

	/**
	 * Unique IDs of view states that are tracked by the (ever been rendered & not deleted), indexed by their persistent ID. 
	 * The sparse array defines a semi-compact range that can be used to maintain data for each view state in e.g., scene extensions.
	 */
	TSparseArray<int32> PersistentViewStateViewKeys;

	/** 
	 * Get the upper bound on the persistent view index. 
	 */
	int32 GetMaxPersistentViewId() const { return PersistentViewStateViewKeys.GetMaxIndex(); }

	FPersistentUniformBuffers UniformBuffers;

#if RHI_RAYTRACING
	/** Force a refresh of all cached ray tracing data in the scene (when path tracing mode changes or coarse mesh streaming for example). */
	void RefreshCachedRayTracingData();
#endif

	// Scene-owned SceneData state (the scene's synchronization domain + primitive data manager) - pimpl to keep the internals out of the header.
	TPimplPtr<FSceneDataImpl> SceneDataImpl;
	/** Read/write accessible data interface (alias into SceneDataImpl). */
	FScenePrimitiveDataRenderer& PrimitiveData;

	/** Map from FPrimitiveComponentId to FPrimitiveSceneInfo*. */
	TMap<FPrimitiveComponentId, FPrimitiveSceneInfo*> PrimitiveComponentIdToInfoMap;

	/**
	 * Whether the always-visible fast path is active this scene update: such primitives skip frustum
	 * culling, occlusion and relevance entirely (visibility bits set directly, see PrimitiveData.AlwaysVisible).
	 * Recomputed once per UpdateAllPrimitiveSceneInfos so it is stable for the frame.
	 */
	bool bSkipAlwaysVisible = false;

	bool ShouldSkipAlwaysVisible() const
	{
		return bSkipAlwaysVisible;
	}

	/** Primitives whose cached static meshes baked a fallback material render proxy for a still proxy-less material instance (see AddMaterialFallbackProxyDependency). */
	struct FMaterialFallbackDependents
	{
		/** Written by the parallel static-mesh bake and by game-thread materialization/destruction. */
		FCriticalSection Lock;
		/** Keys are identities only, never dereferenced; purged on materialization/destruction. Stale or recycled indices are tolerated at drain. */
		TMap<const UMaterialInterface*, TSet<SceneData::FPrimitiveId>> DependentsByInstance;
	};
	FMaterialFallbackDependents MaterialFallbackDependents;

	/** Rebuilds the primitive's static meshes (DrawStaticElements again, not only the cached commands) in the next Update. Any thread. */
	void RequestStaticMeshRebuild(SceneData::FPrimitiveId ScenePrimitiveId)
	{
		FScopeLock ScopeLock(&PendingStaticMeshRebuildsLock);
		PendingStaticMeshRebuilds.Add(ScenePrimitiveId);
	}

	virtual void RequestStaticMeshRebuild(FPrimitiveSceneInfo& PrimitiveSceneInfo) override
	{
		// A primitive not added yet bakes its static meshes when it is.
		const SceneData::FPrimitiveId ScenePrimitiveId = PrimitiveSceneInfo.GetSceneDataId();
		if (ScenePrimitiveId.IsValid())
		{
			RequestStaticMeshRebuild(ScenePrimitiveId);
		}
	}

	FCriticalSection PendingStaticMeshRebuildsLock;
	TArray<SceneData::FPrimitiveId> PendingStaticMeshRebuilds;

	/**
	 * Defines a bucket "type" in the sorted order of the primitive arrays, as defined by the type-offset table.
	 */
	struct FPrimitiveSceneProxyType
	{
		FPrimitiveSceneProxyType(const FPrimitiveSceneProxy *PrimitiveSceneProxy);
		bool operator ==(const FPrimitiveSceneProxyType&) const = default;

		SIZE_T ProxyTypeHash; 
		bool bIsAlwaysVisible;

		friend uint32 GetTypeHash(const FPrimitiveSceneProxyType& PrimitiveSceneProxyType)
		{
			return HashCombineFast(GetTypeHash(PrimitiveSceneProxyType.ProxyTypeHash), GetTypeHash(PrimitiveSceneProxyType.bIsAlwaysVisible));
		}
	};

	// Map from FPrimitiveSceneProxyType to integer (by way of the FHashElementId)
	Experimental::TRobinHoodHashSet<FPrimitiveSceneProxyType> PrimitiveTypeIdTable;

	/** The lights in the scene. */
	using FLightSceneInfoCompactSparseArray = TSparseArray<FLightSceneInfoCompact, TAlignedSparseArrayAllocator<alignof(FLightSceneInfoCompact)>>;

	class FLightSceneData : public FLightSceneDataEngine
	{
	public:
		// The data arrays are registered with the manager such that they can share the ID mapping & dirty state tracking.
		TDataArrayDirect<FLightSceneInfoCompact> LightSceneInfoCompact;
		// Lights whose GPU-Scene data must be re-uploaded. Added lights are not marked, filter them with IncludeAdded.
		FDataArrayDirty GPUSceneDirty;
		// Lights whose transform changed, marked by UpdateLightTransform_RenderThread. Added lights are not marked.
		FDataArrayDirty TransformDirty;

		explicit FLightSceneData(SceneData::FLifetimeDomain& InLifetimeDomain)
			: FLightSceneDataEngine(InLifetimeDomain)
			, LightSceneInfoCompact(*this)
			, GPUSceneDirty(*this, TEXT("GPUSceneDirty"))
			, TransformDirty(*this, TEXT("TransformDirty"))
		{ }
	};

	/** Read/write accessible light data interface */
	FLightSceneData LightSceneData;

	/** Shadow casting lights that couldn't get a shadowmap channel assigned and therefore won't have valid dynamic shadows, forward renderer only. */
	TArray<FString> OverflowingDynamicShadowedLights;

private:
	/** Mesh pass settings as last applied on the game thread, to detect a change without reading the render thread copy. */
	FMeshPassSettings MeshPassSettings_GameThread;

	/** Mesh pass settings read by renderers and mesh pass processors. Assigned by a render command enqueued by ApplyMeshPassSettings. */
	FMeshPassSettings MeshPassSettings;

public:
	/** True if a change to SkyLight / Lighting has occurred that requires static draw lists to be updated. */
	bool bScenesPrimitivesNeedStaticMeshElementUpdate;

	TArray<FLightSceneInfo*, TInlineAllocator<4>> DirectionalLights;

	FGPUScene GPUScene;

#if RHI_RAYTRACING
	/** Persistently-allocated ray tracing scene data. */
	FRayTracingScene RayTracingScene;
#endif // RHI_RAYTRACING

	/** The attachment groups in the scene.  The map key is the attachment group's root primitive. */

	/** Precomputed visibility data for the scene. */
	const FPrecomputedVisibilityHandler* PrecomputedVisibilityHandler;

	/** Indicates whether this scene requires hit proxy rendering. */
	bool bRequiresHitProxies;

	/** Whether this is an editor scene. */
	bool bIsEditorScene;

	/** The scene is an editor preview (asset editor or thumbnail) rather than a level. Fixed at creation; false without a world. */
	const bool bIsEditorPreview;

	/** Lumen tracks every primitive even in an editor preview. Fixed at creation; false without a world. */
	const bool bAllowLumenPrimitiveTrackingInPreview;

	/** Set by the rendering thread to signal to the game thread that the scene needs a static lighting build. */
	volatile mutable int32 NumUncachedStaticLightingInteractions;

	volatile mutable int32 NumUnbuiltReflectionCaptures;

	/** GPU Skinning cache, if enabled */
	class FGPUSkinCache* GPUSkinCache;
	class FSkeletalMeshUpdater* SkeletalMeshUpdater;

	/** Store of shared uniform buffers for material parameter collections instanced in this scene. */
	class FMaterialParameterCollectionBufferStore* ParameterCollections;

	/** Collection of scene render extensions. */
	FSceneExtensions SceneExtensions;

	/** List of all the custom render passes that will run the next time the scene is rendered. */
	TArray<FCustomRenderPassRendererInput> CustomRenderPassRendererInputs;

	/** Initialization constructor. InWorld may be null: the scene then has no FX system, skin cache or parameter collection instances. */
	FScene(UWorld* InWorld, bool bInRequiresHitProxies,bool bInIsEditorScene, bool bCreateFXSystem);

	virtual ~FScene();

	FString GetFullWorldName() const { return FullWorldName; }

private:
	friend class FRendererModule;

	/** The module that allocated this scene and tracks it; null for a scene constructed directly, or once that module has shut down. Game thread. */
	FRendererModule* OwningModule = nullptr;

public:
	struct FUpdateParameters
	{
		FViewSceneChangeSet* ViewUpdateChangeSet = nullptr;
		const FGameTime* Time = nullptr;
		EUpdateAllPrimitiveSceneInfosAsyncOps AsyncOps = EUpdateAllPrimitiveSceneInfosAsyncOps::None;
		UE::Tasks::FTask GPUSceneUpdateTaskPrerequisites;
		bool bDestruction = false;

		struct
		{
			/**
			 * Called at the end of the light update, once all the light add/remove/update parallel commands have been processed but before any async task reading light scene proxy data has been launched (GPU-Scene's light data setup task in particular).
			 * This is the last point at which the render thread can safely mutate scene light for this frame, e.g. this is used to update some lights according to the current SkyAtmosphere.
			 * We need to use a lambda to capture the local ViewShowFlags on creation.
			 */
			TFunction<void()> SkyAtmosphereOnRenderBegin;

			TFunction<void(const UE::Tasks::FTask&)> PostStaticMeshUpdate;

		} Callbacks;
	};


	/**
	 * Determines added & removed view states based on the rendered views passed in & the RemovedViews.
	 */
	FViewSceneChangeSet* ProcessViewChanges(FRDGBuilder& GraphBuilder, TConstArrayView<FViewInfo*> AllViews);

	void Update(FRDGBuilder& GraphBuilder, const FUpdateParameters& Parameters);

	// FSceneInterface interface.
	virtual void AddPrimitive(UPrimitiveComponent* Primitive) override;
	virtual void ReleasePrimitive(UPrimitiveComponent* Primitive) override;
	virtual void BatchAddPrimitives(TArrayView<UPrimitiveComponent*> InPrimitives) override;
	virtual void BatchReleasePrimitives(TArrayView<UPrimitiveComponent*> InPrimitives) override;
	virtual void UpdateAllPrimitiveSceneInfos(FRDGBuilder& GraphBuilder, EUpdateAllPrimitiveSceneInfosAsyncOps AsyncOps = EUpdateAllPrimitiveSceneInfosAsyncOps::None) override;
	virtual void UpdateAllPrimitiveSceneInfos(FRHICommandListImmediate& RHICmdList, const FGameTime* Time = nullptr) override;
	UE_DEPRECATED(6.0, "Packed index no longer exists, use the other GetPrimitiveSceneInfo variants instead.")
	virtual RENDERER_API FPrimitiveSceneInfo* GetPrimitiveSceneInfo(int32 PrimitiveIndex) const final;
	virtual RENDERER_API FPrimitiveSceneInfo* GetPrimitiveSceneInfo(FPrimitiveComponentId PrimitiveId) const final;
	virtual RENDERER_API FPrimitiveSceneInfo* GetPrimitiveSceneInfo(const SceneData::FPrimitiveId& ScenePrimitiveId) const final;
	FPrimitiveSceneInfo& GetPrimitiveSceneInfoChecked(const SceneData::FPrimitiveId& ScenePrimitiveId) const
	{
		check(ScenePrimitiveId.IsValid());
		FPrimitiveSceneInfo* PrimitiveSceneInfo = GetPrimitiveSceneInfo(ScenePrimitiveId);
		check(PrimitiveSceneInfo);
		return *PrimitiveSceneInfo;
	}
	virtual bool GetPreviousLocalToWorld(const FPrimitiveSceneInfo* PrimitiveSceneInfo, FMatrix& OutPreviousLocalToWorld) const override;
	virtual ILegacySceneProxyFactory* GetLegacySceneProxyFactory() override;
	virtual bool HasAtmosphereLightRequiringLightingBuild() const override;
	virtual void AddReflectionCapture(UReflectionCaptureComponent* Component) override;
	virtual void RemoveReflectionCapture(UReflectionCaptureComponent* Component) override;
	virtual void GetReflectionCaptureData(UReflectionCaptureComponent* Component, class FReflectionCaptureData& OutCaptureData) override;
	virtual void UpdateBakedReflectionCaptureTransform(UReflectionCaptureComponent* Component) override;
	virtual void ReleaseReflectionCubemap(UReflectionCaptureComponent* CaptureComponent) override;
	virtual void AddPlanarReflection(class UPlanarReflectionComponent* Component) override;
	virtual void RemovePlanarReflection(UPlanarReflectionComponent* Component) override;
	virtual void UpdatePlanarReflectionTransform(UPlanarReflectionComponent* Component) override;
	virtual void UpdateSceneCaptureContents(class USceneCaptureComponent2D* CaptureComponent, ISceneRenderBuilder& SceneRenderBuilder) override;
	virtual void UpdateSceneCaptureContents(class USceneCaptureComponentCube* CaptureComponent, ISceneRenderBuilder& SceneRenderBuilder) override;
	virtual void UpdatePlanarReflectionContents(UPlanarReflectionComponent* CaptureComponent, const FViewFamilyRenderInputs& MainRenderInputs, ISceneRenderBuilder& SceneRenderBuilder) override;
	virtual void AllocateReflectionCaptures(const TArray<UReflectionCaptureComponent*>& NewBakedCaptures, const TCHAR* CaptureReason, bool bVerifyOnlyCapturing, bool bCapturingForMobile, bool bInsideTick) override;
	virtual void ResetReflectionCaptures(bool bOnlyIfOOM) override;
	virtual bool HasRuntimeReflectionCaptures() const override;
	virtual void UpdateReflectionCaptures(bool bInsideTick, const TCHAR* CaptureReason, bool bVerifyOnlyCapturing, bool bCapturingForMobile) override;
	virtual void EnqueueBakedReflectionCaptureUpdate(UReflectionCaptureComponent* Component) override;
	virtual void RemoveBakedReflectionCaptureUpdate(UReflectionCaptureComponent* Component) override;
	virtual bool HasReflectionCapturesToUpdate() const override;
	virtual void UpdateSkyCaptureContents(const USkyLightComponent* CaptureComponent, bool bCaptureEmissiveOnly, UTextureCube* SourceCubemap, const TRefCountPtr<FSkyLightCaptureResult>& OutResult, const TRefCountPtr<FSkyLightColorScale>& OutColorScale, TArray<FFloat16Color>* OutRadianceMap) override;
	virtual void AddPrecomputedLightVolume(const class FPrecomputedLightVolume* Volume) override;
	virtual void RemovePrecomputedLightVolume(const class FPrecomputedLightVolume* Volume) override;
	virtual bool HasPrecomputedVolumetricLightmap_RenderThread() const override;
	virtual void AddPrecomputedVolumetricLightmap(const class FPrecomputedVolumetricLightmap* Volume, bool bIsPersistentLevel) override;
	virtual void RemovePrecomputedVolumetricLightmap(const class FPrecomputedVolumetricLightmap* Volume) override;
	virtual void AddRuntimeVirtualTexture(class URuntimeVirtualTextureComponent* Component) override;
	virtual void RemoveRuntimeVirtualTexture(class URuntimeVirtualTextureComponent* Component) override;
	virtual void GetRuntimeVirtualTextureHidePrimitiveMask(uint8& bHideMaskEditor, uint8& bHideMaskGame) const override;
	virtual void InvalidateRuntimeVirtualTexture(class URuntimeVirtualTextureComponent* Component, FBoxSphereBounds const& WorldBounds, EVTInvalidatePriority InvalidatePriority) override;
	virtual void RequestPreloadRuntimeVirtualTexture(class URuntimeVirtualTextureComponent* Component, FBoxSphereBounds const& WorldBounds, int32 Level) override;
	virtual void InvalidatePathTracedOutput(PathTracing::EInvalidateReason InvalidateReason = PathTracing::EInvalidateReason::Uncategorized) override;
	virtual void InvalidateLumenSurfaceCache_GameThread(UPrimitiveComponent* Component) override;
	virtual void GetPrimitiveUniformShaderParameters_RenderThread(const FPrimitiveSceneInfo* PrimitiveSceneInfo, bool& bHasPrecomputedVolumetricLightmap, FMatrix& PreviousLocalToWorld, int32& SingleCaptureIndex, bool& bOutputVelocity) const override;
	virtual void BuildPrimitiveUniformShaderParameters_RenderThread(const FPrimitiveSceneInfo* PrimitiveSceneInfo, FPrimitiveUniformShaderParametersBuilder& Builder) const override;

	virtual void AddHairStrands(FHairStrandsInstance* Proxy) override;
	virtual void RemoveHairStrands(FHairStrandsInstance* Proxy) override;

	virtual void GetLightIESAtlasSlot(const FLightSceneProxy* Proxy, FLightRenderParameters* Out) override;
	virtual void GetRectLightAtlasSlot(const FRectLightSceneProxy* Proxy, FLightRenderParameters* Out) override;

	virtual void RegisterAmbientLightingVolumeCapture(class UAmbientLightingVolumeComponent& Component) override;
	virtual void UnregisterAmbientLightingVolumeCapture(class UAmbientLightingVolumeComponent& Component) override;

	virtual FSkyAtmosphereRenderSceneInfo* GetSkyAtmosphereSceneInfo() override;
	virtual const FSkyAtmosphereRenderSceneInfo* GetSkyAtmosphereSceneInfo() const override;

	virtual IAnimBankTransformProvider* GetAnimBankTransformProvider() override;
	virtual IAnimRuntimeTransformProvider* GetAnimRuntimeTransformProvider() override;
	virtual IAnimSequenceTransformProvider* GetAnimSequenceTransformProvider() override;
	virtual ISkinningSceneExtension* GetSkinningSceneExtension() override;

	virtual void SetPhysicsField(class FPhysicsFieldSceneProxy* PhysicsFieldSceneProxy) override;
	virtual void ResetPhysicsField() override;

	virtual FVolumetricCloudRenderSceneInfo* GetVolumetricCloudSceneInfo() override;
	virtual const FVolumetricCloudRenderSceneInfo* GetVolumetricCloudSceneInfo() const override;

	virtual void AddWindSource(UWindDirectionalSourceComponent* WindComponent) override;
	virtual void RemoveWindSource(UWindDirectionalSourceComponent* WindComponent) override;
	virtual void UpdateWindSource(UWindDirectionalSourceComponent* WindComponent) override;
	virtual void GetWindParameters_GameThread(const FVector& Position, FVector& OutDirection, float& OutSpeed, float& OutMinGustAmt, float& OutMaxGustAmt) const override;
	virtual void AddSpeedTreeWind(FVertexFactory* VertexFactory, const UStaticMesh* StaticMesh) override;
	virtual void RemoveSpeedTreeWind_RenderThread(FVertexFactory* VertexFactory, const UStaticMesh* StaticMesh) override;
	virtual void UpdateSpeedTreeWind(double CurrentTime) override;
	virtual FRHIUniformBuffer* GetSpeedTreeUniformBuffer(const FVertexFactory* VertexFactory) const override;
	virtual void DumpUnbuiltLightInteractions( FOutputDevice& Ar ) const override;
	virtual void UpdateParameterCollections(const TArray<FMaterialParameterCollectionInstanceResource*>& InParameterCollections) override;

	virtual bool RequestGPUSceneUpdate(FPrimitiveSceneInfo& PrimitiveSceneInfo, EPrimitiveDirtyState PrimitiveDirtyState) override;
	virtual bool RequestUniformBufferUpdate(FPrimitiveSceneInfo& PrimitiveSceneInfo) override;

	virtual void ReloadNaniteFixedFunctionBins() override;

	FVirtualShadowMapArrayCacheManager* GetVirtualShadowMapCache();

	virtual void AddPrimitive(FPrimitiveSceneDesc* Primitive) override;
	virtual void ReleasePrimitive(FPrimitiveSceneDesc* Primitive) override;

	virtual void BatchAddPrimitives(TArrayView<FPrimitiveSceneDesc*> InPrimitives) override;
	virtual void BatchReleasePrimitives(TArrayView<FPrimitiveSceneDesc*> InPrimitives) override;

	virtual void BatchRemovePrimitives(TConstArrayView<FPrimitiveProxyRelease> InPrimitives) override;
		
	/**
	 * Retrieves the lights interacting with the passed in primitive and adds them to the out array.
	 *
	 * @param	Primitive				Primitive to retrieve interacting lights for
	 * @param	RelevantLights	[out]	Array of lights interacting with primitive
	 */
	virtual void GetRelevantLights( UPrimitiveComponent* Primitive, TArray<const ULightComponent*>* RelevantLights ) const override;

	/** Retrieves the number of lights interacting with the passed in primitive. */
	virtual int32 GetRelevantLightCount(UPrimitiveComponent* Primitive) const override;

	/** Sets the precomputed visibility handler for the scene, or NULL to clear the current one. */
	virtual void SetPrecomputedVisibility(const FPrecomputedVisibilityHandler* InPrecomputedVisibilityHandler) override;

	/** Update render states that possibly cached inside renderer, like mesh draw commands. More lightweight than re-registering the scene proxy. */
	virtual void UpdateCachedRenderStates(FPrimitiveSceneProxy* SceneProxy) override;

	virtual void AddMaterialFallbackProxyDependency(const class UMaterialInstance* MaterialInstance, FPrimitiveSceneInfo* Primitive) override;

	/** Updates the FEditorSceneDataExtension selection state for this PrimitiveSceneInfo */
	virtual void UpdatePrimitiveSelectedState_RenderThread(const FPrimitiveSceneInfo* PrimitiveSceneInfo, bool bIsSelected) override;
	virtual void UpdatePrimitiveVelocityState_RenderThread(FPrimitiveSceneInfo* PrimitiveSceneInfo, bool bIsBeingMoved) override;

	virtual void UpdateEarlyZPassMode() override;

	/** Returns whether the mesh pass settings derived from the current console variables differ from the applied ones. */
	bool HaveMeshPassSettingsChanged() const;

	/**
	 * Applies the mesh pass settings derived from the current console variables. Cached mesh draw commands don't follow, so call it
	 * inside a render state recreate.
	 */
	void ApplyMeshPassSettings();

	const FMeshPassSettings& GetMeshPassSettings() const
	{
		check(IsInParallelRenderingThread());
		return MeshPassSettings;
	}

	/** The scene's mesh pass settings, or the settings computed from the current console variables when there is no scene (PSO precaching). */
	static FMeshPassSettings GetOrComputeMeshPassSettings(const FScene* Scene, ERHIFeatureLevel::Type InFeatureLevel);

	EDepthDrawingMode GetEarlyZPassMode() const
	{
		return GetMeshPassSettings().EarlyZPassMode;
	}

	bool IsEarlyZPassMovable() const
	{
		return GetMeshPassSettings().bEarlyZPassMovable;
	}

	FExclusiveDepthStencil::Type GetDefaultBasePassDepthStencilAccess() const
	{
		return GetMeshPassSettings().DefaultBasePassDepthStencilAccess;
	}

	virtual void Release() override;
	virtual UWorld* GetWorld() const override { return World; }

	/** Computes the default base pass depth stencil access from the current settings. */
	static FExclusiveDepthStencil::Type ComputeDefaultBasePassDepthStencilAccess(ERHIFeatureLevel::Type InFeatureLevel);

	/** Computes the early Z pass mode from the current settings. */
	static void ComputeEarlyZPassMode(ERHIFeatureLevel::Type InFeatureLevel, EDepthDrawingMode& OutZPassMode, bool& bOutEarlyZPassMovable);

	/**
	 * @return		true if hit proxies should be rendered in this scene.
	 */
	bool RequiresHitProxies() const;

	SIZE_T GetSizeBytes() const;

	/**
	* Return the scene to be used for rendering
	*/
	virtual FScene* GetRenderScene() final { return this; }
	virtual const FScene* GetRenderScene() const final { return this; }

	virtual void OnWorldCleanup() override;


	virtual void UpdateSceneSettings(AWorldSettings* WorldSettings) override;

	virtual class FGPUSkinCache* GetGPUSkinCache() override
	{
		return GPUSkinCache;
	}

	virtual class FSkeletalMeshUpdater* GetSkeletalMeshUpdater() override
	{
		return SkeletalMeshUpdater;
	}

	virtual void GetComputeTaskWorkers(TArray<class IComputeTaskWorker*>& OutWorkers) const override;

#if RHI_RAYTRACING
	virtual void UpdateCachedRayTracingState(class FPrimitiveSceneProxy* SceneProxy) override;

	FRayTracingDynamicGeometryUpdateManager* GetRayTracingDynamicGeometryUpdateManager();
#endif

	virtual void UpdateCachedLightingChannelMask(FPrimitiveSceneInfo& PrimitiveSceneInfo) override;

	/**
	 * Sets the FX system associated with the scene.
	 */
	virtual void SetFXSystem( class FFXSystemInterface* InFXSystem ) override;

	/**
	 * Get the FX system associated with the scene.
	 */
	virtual class FFXSystemInterface* GetFXSystem() override;

	/**
	 * Exports the scene.
	 *
	 * @param	Ar		The Archive used for exporting.
	 **/
	virtual void Export( FArchive& Ar ) const override;

	virtual FMaterialParameterCollectionBufferStore* GetParameterCollectionBufferStore() const override
	{
		return ParameterCollections;
	}

	virtual void ApplyWorldOffset(const FVector& InOffset) override;

	virtual void OnLevelAddedToWorld(const FName& InLevelName, UWorld* InWorld, bool bIsLightingScenario) override;
	virtual void OnLevelRemovedFromWorld(const FName& LevelRemovedName, UWorld* InWorld, bool bIsLightingScenario) override;

	virtual void AdjustVisibleLights(int32 LightDelta) override
	{
		NumVisibleLights_AnyThread += LightDelta;
	}

	virtual bool HasAnyLights() const override;

	virtual bool IsEditorScene() const override { return bIsEditorScene; }

	virtual void StartFrame() override;

	virtual void EndFrame(FRHICommandListImmediate& RHICmdList, const FGameTime& Time) override;

	/**
	 * Returns the current "FrameNumber" where frame corresponds to how many times FRendererModule::BeginRenderingViewFamilies has been called.
	 * Thread safe, and returns a different copy for game/render thread. GetFrameNumberRenderThread can only be called from the render thread. 
	 */
	virtual uint32 GetFrameNumber() const override;
	inline uint32 GetFrameNumberRenderThread() const { return SceneFrameNumberRenderThread; }

	virtual void IncrementFrameNumber() override;

	/**
	 * Maximum used persistent Primitive Index, use to size arrays that store primitive data indexed by FPrimitiveSceneInfo::ScenePrimitiveId.
	 * Only changes during UpdateAllPrimitiveSceneInfos.
	 */
	int32 GetMaxPersistentPrimitiveIndex() const;

	/** Number of primitives currently in the scene. */
	FORCEINLINE int32 GetNumPrimitives() const
	{
		return PrimitiveData.Num();
	}

	/**
	 * Translate a primitive component id to the persistent index of the primitive currently registered for it.
	 * Invalid if no such primitive is in the scene. Intended for add/remove/update paths - runtime lookups should use persistent indices directly.
	 */
	SceneData::FPrimitiveId GetPersistentPrimitiveIndex(FPrimitiveComponentId PrimitiveId) const
	{
		FPrimitiveSceneInfo* const* SceneInfo = PrimitiveComponentIdToInfoMap.Find(PrimitiveId);
		return SceneInfo ? (*SceneInfo)->GetSceneDataId() : SceneData::FPrimitiveId{};
	}

	bool GetForceNoPrecomputedLighting() const
	{
		return bForceNoPrecomputedLighting;
	}

	/** The task that adds this update's primitives to the light-primitive pairs. */
	void WaitForLightPrimitivePairTask()
	{
		CSV_SCOPED_SET_WAIT_STAT(LightPrimitiveInteractions);
		LightPrimitivePairTask.Wait();
	}

	const UE::Tasks::FTask& GetLightPrimitivePairTask() const
	{
		return LightPrimitivePairTask;
	}

	const UE::Tasks::FTask& GetGPUSkinUpdateTask() const
	{
		return GPUSkinUpdateTask;
	}

	const UE::Tasks::FTask& GetGPUSkinCacheTask() const
	{
		return GPUSkinCacheTask;
	}

	void AddGPUSkinCacheAsyncComputeWait(FRDGBuilder& GraphBuilder) const;

	void WaitForCacheMeshDrawCommandsTask()
	{
		CSV_SCOPED_SET_WAIT_STAT(CacheMeshDrawCommands);
		CacheMeshDrawCommandsTask.Wait();
	}

	const UE::Tasks::FTask& GetCacheMeshDrawCommandsTask() const
	{
		return CacheMeshDrawCommandsTask;
	}

	/**
	 * Must be waited on before reading a material proxy's cached uniform expressions (e.g. its uniform buffer).
	 * TODO: model the uniform expression caches as a SceneData::TResource instead, so tasks declare the
	 * read/write and pick the dependency up automatically rather than passing this handle around.
	 */
	const UE::Tasks::FTask& GetUpdateUniformExpressionsTask() const
	{
		return UpdateUniformExpressionsTask;
	}

#if RHI_RAYTRACING
	void WaitForCacheRayTracingPrimitivesTask()
	{
		CSV_SCOPED_SET_WAIT_STAT(CacheRayTracingPrimitives);
		CacheRayTracingPrimitivesTask.Wait();
	}

	const UE::Tasks::FTask& GetCacheRayTracingPrimitivesTask()
	{
		return CacheRayTracingPrimitivesTask;
	}
#endif

	const UE::Tasks::FTask& GetDeletePrimitiveSceneInfoTask() const
	{
		return DeletePrimitiveSceneInfoTask;
	}

#if !(UE_BUILD_SHIPPING || UE_BUILD_TEST)
	void DebugRender(TArrayView<FViewInfo> Views);
#endif

	template<typename TExtension>
	TExtension* GetExtensionPtr() { return SceneExtensions.GetExtensionPtr<TExtension>(); }
	template<typename TExtension>
	const TExtension* GetExtensionPtr() const { return SceneExtensions.GetExtensionPtr<TExtension>(); }
	template<typename TExtension>
	TExtension& GetExtension() { return SceneExtensions.GetExtension<TExtension>(); }
	template<typename TExtension>
	const TExtension& GetExtension() const { return SceneExtensions.GetExtension<TExtension>(); }

	/**
	 * Fills the Scene UB blocks owned by scene extensions with the scene's values, for draws without a scene renderer.
	 * A null scene writes the no-scene values.
	 */
	static void SetSceneUniformsNoRenderer(const FScene* Scene, FSceneUniformBuffer& SceneUniforms);

	virtual bool AddCustomRenderPass(const FSceneViewFamily* ViewFamily, const FCustomRenderPassRendererInput& CustomRenderPassInput) override;

	class FInstanceCullingOcclusionQueryRenderer* InstanceCullingOcclusionQueryRenderer = nullptr;

	/**
	 * Retrieves the lights interacting with the passed in primitive and adds them to the out array.
	 * Render thread version of function.
	 * @param	PrimitiveSceneProxy		Proxy of Primitive to retrieve interacting lights for
	 * @param	RelevantLights	[out]	Array of lights interacting with primitive
	 */
	void GetRelevantLights_RenderThread( const FPrimitiveSceneProxy* PrimitiveSceneProxy, TArray<const FLightSceneProxy*> &OutRelevantLights ) const;

	/** Returns true if the scene requires the use of debug material permutations. */
	bool RequiresDebugMaterials() const { return PersistentViewStateDebugFlags != 0; }

     /** Update the DrawnInGame and the DrawnInEditor flags on the provided scene proxies */
	virtual void UpdatePrimitivesIsDrawn_RenderThread(TArrayView<FPrimitiveSceneProxy*> PrimitiveSceneProxies, bool bIsDrawn) override;

protected:

private:
	void ProcessPendingPrimitiveAddToScene();

	template<class T> 	
	void BatchAddPrimitivesInternal(TArrayView<T*> InPrimitives);

	template<class T> 	
	void BatchReleasePrimitivesInternal(TArrayView<T*> InPrimitives);	

	
	void RemoveViewState_RenderThread(FSceneViewState* ViewState);

	void AssignAvailableShadowMapChannelForLight(FLightSceneInfo* LightSceneInfo);

	/**
	 * Adds a light to the scene.  Called in the rendering thread by FLightSceneExtension.
	 * @param LightSceneInfo - The light being added.
	 */
	void AddLightSceneInfo_RenderThread(FLightSceneInfo* LightSceneInfo);

	/**
	 * Removes a light from the scene.  Called in the rendering thread by FLightSceneExtension.
	 * @param LightSceneInfo - The light being removed.
	 */
	void RemoveLightSceneInfo_RenderThread(FLightSceneInfo* LightSceneInfo);

	void UpdateLightTransform_RenderThread(SceneData::FLightId SceneLightId, FLightSceneInfo* LightSceneInfo, const FMatrix& LightToWorld, const FVector4& Position);

	/**
	 * Shifts scene data by provided delta
	 * Called on world origin changes
	 * 
	 * @param	InOffset	Delta to shift scene by
	 */
	void ApplyWorldOffset_RenderThread(FRHICommandListBase& RHICmdList, const FVector& InOffset);

private:
	FString FullWorldName;

	UE::Tasks::FTask LightPrimitivePairTask;
	UE::Tasks::FTask GPUSkinUpdateTask;
	UE::Tasks::FTask GPUSkinCacheTask;
	UE::Tasks::FTask CacheMeshDrawCommandsTask;
	UE::Tasks::FTask UpdateUniformExpressionsTask;
#if RHI_RAYTRACING
	UE::Tasks::FTask CacheRayTracingPrimitivesTask;
#endif
	// Deletes the proxies removed by the last Update; their destructors can release render resources (e.g. ray tracing geometry).
	UE::Tasks::FTask DeletePrimitiveSceneInfoTask;

	TPimplPtr<FLegacySceneProxyFactory> LegacySceneProxyFactory;

	/** Bit mask of debug request flags for all the views in PersistentViewStateUniqueIDs. */
	uint64 PersistentViewStateDebugFlags;

	/** 
	 * The number of visible lights in the scene
	 */
	std::atomic<int32> NumVisibleLights_AnyThread;

	/** Frame number incremented per-family (except if there are multiple view families in one render call) viewing this scene. */
	uint32 SceneFrameNumber;
	uint32 SceneFrameNumberRenderThread;

	uint32 LastTimedUpdateFrameCounter = UINT32_MAX;

	/** Whether world settings has bForceNoPrecomputedLighting set */
	bool bForceNoPrecomputedLighting;

	friend class FSceneViewState;
	// Runs the light updates from the light state stream, through the light functions above.
	friend class FLightSceneExtension;
	// Runs the primitive updates from the primitive state stream.
	friend class FPrimitiveSceneExtension;
};

inline bool ShouldIncludeDomainInMeshPass(EMaterialDomain Domain)
{
	// Non-Surface domains can be applied to static meshes for thumbnails or material editor preview
	// Volume domain materials however must only be rendered in the voxelization pass
	return Domain != MD_Volume;
}

