// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

/*=============================================================================
	Scene.cpp: Scene manager implementation.
=============================================================================*/

#include "CoreMinimal.h"
#include "Engine/Level.h"
#include "Engine/TextureLightProfile.h"
#include "PostProcess/ACESUtils.h"
#include "ShadowDepthCaptureView.h"
#include "HAL/ThreadSafeCounter.h"
#include "HAL/PlatformFileManager.h"
#include "Stats/Stats.h"
#include "HAL/IConsoleManager.h"
#include "Misc/App.h"
#include "Modules/ModuleManager.h"
#include "UObject/Package.h"
#include "UObject/UObjectIterator.h"
#include "Misc/PackageName.h"
#include "Components/ActorComponent.h"
#include "ComponentReregisterContext.h"
#include "RHI.h"
#include "RenderingThread.h"
#include "RenderResource.h"
#include "UniformBuffer.h"
#include "SceneTypes.h"
#include "SceneInterface.h"
#include "SceneUtils.h"
#include "Components/PrimitiveComponent.h"
#include "PhysicsSyncInsights.h"
#include "MaterialShared.h"
#include "Materials/MaterialInstance.h"
#include "ProfilingDebugging/CsvProfiler.h"
#include "Materials/MaterialRenderProxyDependencies.h"
#include "PrimitiveTracing.h"
#include "PrimitiveDrawingUtils.h"
#include "PrecomputedLightVolume.h"
#include "PrecomputedVolumetricLightmap.h"
#include "Components/LightComponent.h"
#include "GameFramework/WorldSettings.h"
#include "Components/DecalComponent.h"
#include "Components/RuntimeVirtualTextureComponent.h"
#include "Components/InstancedStaticMeshComponent.h"
#include "ScenePrivateBase.h"
#include "SceneCore.h"
#include "RayTracing/RayTracingGeometryManager.h"
#include "Rendering/MotionVectorSimulation.h"
#include "PrimitiveSceneInfo.h"
#include "LogRenderer.h"
#include "LightSceneInfo.h"
#include "LightMapRendering.h"
#include "LocalFogVolumeRendering.h"
#include "SkyAtmosphereRendering.h"
#include "VolumetricCloudRendering.h"
#include "SkyLightSceneExtension.h"
#include "BasePassRendering.h"
#include "MobileBasePassRendering.h"
#include "PrimitiveSceneDesc.h"
#include "LightSceneDesc.h"
#include "LegacySceneProxyFactory.h"
#include "ScenePrivate.h"
#include "RendererModuleExtensions.h"
#include "StaticMeshes/StaticMeshSceneExtension.h"
#include "Velocity/VelocitySceneExtension.h"
#include "AmbientLightingVolumeSceneProxy.h"
#include "SkyAtmosphereSceneProxy.h"
#include "SkyLightSceneProxy.h"
#include "RendererModule.h"
#include "StaticMeshResources.h"
#include "ParameterCollection.h"
#include "Materials/MaterialUpdateContext.h"
#include "Materials/ParameterCollectionBufferStore.h"
#include "DistanceFieldAmbientOcclusion.h"
#include "EngineModule.h"
#include "FXSystem.h"
#include "FogRendering.h"
#include "HairStrands/HairStrandsSceneExtension.h"
#include "DistanceFieldLightingShared.h"
#include "DistanceField/DistanceFieldSceneExtension.h"
#include "CapsuleShadowRendering.h"
#include "DirectionalLightSceneExtension.h"
#include "PhysicsFieldSceneExtension.h"
#include "WindSceneExtension.h"
#include "Lumen/LumenSceneData.h"
#include "Lumen/LumenSceneExtension.h"
#include "LumenPT/LumenPT.h"
#include "PlanarReflectionSceneProxy.h"
#include "Engine/StaticMesh.h"
#include "GPUSkinCache.h"
#include "SkeletalMeshUpdater.h"
#include "DynamicShadowMapChannelBindingHelper.h"
#include "GPUScene.h"
#include "HAL/LowLevelMemStats.h"
#include "HAL/LowLevelMemTracker.h"
#include "VT/RuntimeVirtualTextureEnum.h"
#include "VT/RuntimeVirtualTextureSceneExtension.h"
#include "VT/RuntimeVirtualTextureSceneProxy.h"
#include "VT/VirtualTextureSystem.h"
#include "HairStrandsInterface.h"
#include "VelocityRendering.h"
#include "Lights/RectLightSceneProxy.h"
#include "RectLightTextureManager.h"
#include "RenderCore.h"
#include "SceneRenderBuilder.h"
#include "IESTextureManager.h"
#include "Materials/MaterialRenderProxy.h"
#include "ProfilingDebugging/AssetMetadataTrace.h"
#include "ProfilingDebugging/CountersTrace.h"
#include "StateStreamCreator.h"
#include "StateStreamManager.h"
#include "StateStreamTypeId.h"
#include "SceneCulling/SceneCulling.h"
#include "InstanceCulling/InstanceCullingOcclusionQuery.h"
#include "ComputeWorkerInterface.h"
#include "Nanite/NaniteMaterialsSceneExtension.h"
#include "Skinning/SkinningSceneExtension.h"
#include "ComputeTaskSceneExtension.h"
#include "ObjectCacheContext.h"
#include "Animation/AnimBank.h"
#include "Skinning/AnimBankTransformProvider.h"
#include "Skinning/AnimRuntimeTransformProvider.h"
#include "Skinning/AnimSequenceTransformProvider.h"
#include "Skinning/SkinningTransformProvider.h"
#include "PathTracing.h"
#include "SceneViewState.h"
#include "RayTracing/RaytracingOptions.h"
#include "RenderTargetPool.h"
#include "ScenePrimitiveDataRenderer.h"
#include "LevelCommandSceneExtension.h"
#include "PrimitiveOctreeExtension.h"
#include "ReflectionEnvironmentSceneExtension.h"
#include "IndirectLightingSceneExtension.h"
#include "VolumetricLightmapSceneExtension.h"

#if RHI_RAYTRACING
#include "Nanite/NaniteRayTracing.h"
#include "RayTracing/RayTracing.h"
#include "RayTracing/RayTracingScene.h"
#include "RayTracing/RayTracingSceneExtension.h"
#include "RayTracing/RayTracingInstanceMask.h"
#endif // RHI_RAYTRACING

#include "RHIGPUReadback.h"

#include "VirtualShadowMaps/VirtualShadowMapCacheManager.h"
#include "Shadows/ShadowScene.h"
#include "Shadows/ShadowSceneExtension.h"
#include "Shadows/LightPrimitivePairSceneExtension.h"
#include "VariableRateShadingImageManager.h"
#include "StateStream/StateStreamPrimitiveUtils.h"
#include "StateStream/StateStreamRenderInterface.h"
#include "StateStream/StateStreamSubsystem.h"
#include "LightSceneExtension.h"
#include "PrimitiveSceneExtension.h"
#include "Streaming/SimpleStreamableAssetManager.h"
#include "ComponentRecreateRenderStateContext.h"

#include "EditorSceneDataExtension.h"
#include "PrimitiveUniformShaderParametersBuilder.h"
#include "PrimitiveSceneShaderData.h"

/** Affects BasePassPixelShader.usf so must relaunch editor to recompile shaders. */
static TAutoConsoleVariable<int32> CVarEarlyZPassOnlyMaterialMasking(
	TEXT("r.EarlyZPassOnlyMaterialMasking"),
	1,
	TEXT("Whether to compute materials' mask opacity only in early Z pass. Changing this setting requires restarting the editor.\n")
	TEXT("Note: Needs r.EarlyZPass == 2 && r.EarlyZPassMovable == 1"),
	ECVF_RenderThreadSafe | ECVF_ReadOnly
);

TAutoConsoleVariable<int32> CVarEarlyZPass(
	TEXT("r.EarlyZPass"),
	3,
	TEXT("Whether to use a depth only pass to initialize Z culling for the base pass. Cannot be changed at runtime.\n")
	TEXT("Note: also look at r.EarlyZPassMovable\n")
	TEXT("  0: off\n")
	TEXT("  1: good occluders only: not masked, and large on screen\n")
	TEXT("  2: all opaque (including masked)\n")
	TEXT("  x: use built in heuristic (default is 3)"),
	ECVF_Scalability);

static TAutoConsoleVariable<int32> CVarMobileEarlyZPass(
	TEXT("r.Mobile.EarlyZPass"),
	0,
	TEXT("Whether to use a depth only pass to initialize Z culling for the mobile base pass. Changing this setting requires restarting the editor.\n")
	TEXT("  0: off\n")
	TEXT("  1: all opaque \n")
	TEXT("  2: masked primitives only \n"),
	ECVF_ReadOnly
);

static TAutoConsoleVariable<int32> CVarBasePassWriteDepthEvenWithFullPrepass(
	TEXT("r.BasePassWriteDepthEvenWithFullPrepass"),
	0,
	TEXT("0 to allow a readonly base pass, which skips an MSAA depth resolve, and allows masked materials to get EarlyZ (writing to depth while doing clip() disables EarlyZ) (default)\n")
	TEXT("1 to force depth writes in the base pass.  Useful for debugging when the prepass and base pass don't match what they render."));

int32 GVisibilitySkipAlwaysVisible = 1;
static FAutoConsoleVariableRef CVarVisibilitySkipAlwaysVisible(
	TEXT("r.Visibility.SkipAlwaysVisible"),
	GVisibilitySkipAlwaysVisible,
	TEXT("Whether visibility passes should skip primitives marked always visible")
	TEXT("0: All primitives are processed by visibility passes")
	TEXT("1: Only primitives not marked with bAlwaysVisible will be processed by visibility passes"),
	ECVF_RenderThreadSafe
);

static TAutoConsoleVariable<int32> CVarVisibilityLocalLightPrimitiveInteraction(
	TEXT("r.Visibility.LocalLightPrimitiveInteraction"),
	2,
	TEXT("Whether to allow computing local primitive interactions. May greatly speedup render thread time if not needed.\n")
	TEXT("0 - disabled\n")
	TEXT("1 - enabled\n")
	TEXT("2 - enabled if MegaLights/LumenPT is disabled\n")
	TEXT("Ignored on mobile, which creates them only when required."),
	ECVF_RenderThreadSafe
);

static TAutoConsoleVariable<bool> CVarStateStreamEnsureEnqueueSceneUpdate(
	TEXT("r.StateStream.EnsureEnqueueSceneUpdate"),
	false,
	TEXT("Ensure that FScene::Update runs inside an ENQUEUE_SCENE_UPDATE command, so the state stream game tick was sealed first."),
	ECVF_RenderThreadSafe
);

DECLARE_CYCLE_STAT(TEXT("DeferredShadingSceneRenderer MotionBlurStartFrame"), STAT_FDeferredShadingSceneRenderer_MotionBlurStartFrame, STATGROUP_SceneRendering);

TRACE_DECLARE_INT_COUNTER(ScenePrimitives, TEXT("Scene/Primitives"));
TRACE_DECLARE_INT_COUNTER(ScenePrimitivesAdds, TEXT("Scene/Primitives/Adds"));
TRACE_DECLARE_INT_COUNTER(ScenePrimitivesRemoves, TEXT("Scene/Primitives/Removes"));
TRACE_DECLARE_INT_COUNTER(ScenePrimitivesUpdatesTransforms, TEXT("Scene/Primitives/Updates/Transforms"));
TRACE_DECLARE_INT_COUNTER(ScenePrimitivesUpdatesInstances, TEXT("Scene/Primitives/Updates/Instances"));
TRACE_DECLARE_INT_COUNTER(ScenePrimitivesArrayMax, TEXT("Scene/PrimitiveArrayMax"));
TRACE_DECLARE_INT_COUNTER(SceneLights, TEXT("Scene/Lights"));

/** Global primitive uniform buffer resource containing distance cull faded in */
TGlobalResource< FGlobalDistanceCullFadeUniformBuffer > GDistanceCullFadedInUniformBuffer;

/** Global primitive uniform buffer resource containing dither faded in */
TGlobalResource< FGlobalDitherUniformBuffer > GDitherFadedInUniformBuffer;

// Maintained on the render thread, must not be accessed on any other thread (except worker threads within the scope of a RT command).
static TSet<uint32> FSceneViewState_ActiveViewKeys;

/**
 * Scene-owned SceneData state behind FScene's pimpl: the scene's lifetime domain (every data array and TResource
 * living as long as the scene registers here) and the primitive data manager. Kept out of ScenePrivate.h so the
 * SceneData internals don't leak into it.
 */
class FSceneDataImpl
{
public:
	FSceneDataImpl()
		: LifetimeDomain(SceneData::FDependencyManager::GetGlobal())
		, PrimitiveData(LifetimeDomain)
	{
	}

	SceneData::FLifetimeDomain LifetimeDomain;
	FScenePrimitiveDataRenderer PrimitiveData;
};

extern bool MobileRequiresStaticMeshUpdateOnLocalLightChange(const FStaticShaderPlatform Platform);

FPersistentSkyAtmosphereData::FPersistentSkyAtmosphereData()
	: bInitialised(false)
	, CurrentScreenResolution(0)
	, CurrentDepthResolution(0)
	, CurrentTextureAerialLUTFormat(PF_Unknown)
	, CameraAerialPerspectiveVolumeIndex(0)
	, bSeparatedAtmosphereMieRayLeigh(false)
{
}
void FPersistentSkyAtmosphereData::InitialiseOrNextFrame(ERHIFeatureLevel::Type FeatureLevel, FPooledRenderTargetDesc& AerialPerspectiveDesc, FRHICommandListImmediate& RHICmdList, bool bSeparatedAtmosphereMieRayLeighIn)
{
	if (!bInitialised || (bInitialised && ((AerialPerspectiveDesc.Extent.X != CurrentScreenResolution) || (AerialPerspectiveDesc.Depth != CurrentDepthResolution) 
		|| (AerialPerspectiveDesc.Format != CurrentTextureAerialLUTFormat) || (bSeparatedAtmosphereMieRayLeigh != bSeparatedAtmosphereMieRayLeighIn))))
	{
		bSeparatedAtmosphereMieRayLeigh = bSeparatedAtmosphereMieRayLeighIn;
		CameraAerialPerspectiveVolumeCount = FeatureLevel == ERHIFeatureLevel::ES3_1 ? 2 : 1;
		for (int i = 0; i < CameraAerialPerspectiveVolumeCount; ++i)
		{
			GRenderTargetPool.FindFreeElement(RHICmdList, AerialPerspectiveDesc, CameraAerialPerspectiveVolumes[i], 
				i==0 ? TEXT("SkyAtmosphere.CameraAPVolume0") : TEXT("SkyAtmosphere.CameraAPVolume1"));
			if (bSeparatedAtmosphereMieRayLeigh)
			{
				GRenderTargetPool.FindFreeElement(RHICmdList, AerialPerspectiveDesc, CameraAerialPerspectiveVolumesMieOnly[i],
					i == 0 ? TEXT("SkyAtmosphere.CameraAPVolumeMieOnly0") : TEXT("SkyAtmosphere.CameraAPVolumeMieOnly1"));
				GRenderTargetPool.FindFreeElement(RHICmdList, AerialPerspectiveDesc, CameraAerialPerspectiveVolumesRayOnly[i],
					i == 0 ? TEXT("SkyAtmosphere.CameraAPVolumeRayOnly0") : TEXT("SkyAtmosphere.CameraAPVolumeRayOnly1"));
			}
			else
			{
				CameraAerialPerspectiveVolumesMieOnly[i] = nullptr;
				CameraAerialPerspectiveVolumesRayOnly[i] = nullptr;
			}
		}
		bInitialised = true;
		CurrentScreenResolution = AerialPerspectiveDesc.Extent.X;
		CurrentDepthResolution = AerialPerspectiveDesc.Depth;
		CurrentTextureAerialLUTFormat = AerialPerspectiveDesc.Format;
	}

	CameraAerialPerspectiveVolumeIndex = (CameraAerialPerspectiveVolumeIndex + 1) % CameraAerialPerspectiveVolumeCount;
}
TRefCountPtr<IPooledRenderTarget> FPersistentSkyAtmosphereData::GetCurrentCameraAerialPerspectiveVolume()
{
	check(CameraAerialPerspectiveVolumes[CameraAerialPerspectiveVolumeIndex].IsValid());
	return CameraAerialPerspectiveVolumes[CameraAerialPerspectiveVolumeIndex];
}
TRefCountPtr<IPooledRenderTarget> FPersistentSkyAtmosphereData::GetCurrentCameraAerialPerspectiveVolumeMieOnly()
{
	check(CameraAerialPerspectiveVolumesMieOnly[CameraAerialPerspectiveVolumeIndex].IsValid());
	return CameraAerialPerspectiveVolumesMieOnly[CameraAerialPerspectiveVolumeIndex];
}
TRefCountPtr<IPooledRenderTarget> FPersistentSkyAtmosphereData::GetCurrentCameraAerialPerspectiveVolumeRayOnly()
{
	check(CameraAerialPerspectiveVolumesRayOnly[CameraAerialPerspectiveVolumeIndex].IsValid());
	return CameraAerialPerspectiveVolumesRayOnly[CameraAerialPerspectiveVolumeIndex];
}

void FSceneViewState::ResetVolumetricFogState()
{
	LightScatteringHistoryPreExposure = 1.0f;
	PrevLightScatteringViewGridUVToViewRectVolumeUV = FVector2f::One();
	VolumetricFogPrevViewGridRectUVToResourceUV = FVector2f::One();
	VolumetricFogPrevUVMax = FVector2f::One();
	VolumetricFogPrevUVMaxForTemporalBlend = FVector2f::One();
	VolumetricFogPrevResourceGridSize = FIntVector(1, 1, 1);
	LightScatteringHistory = nullptr;
	PrevLightScatteringConservativeDepthTexture = nullptr;
}

/** Default constructor. */
FSceneViewState::FSceneViewState(uint32 InViewKey, EShaderPlatform InShaderPlatform, FSceneViewState* ShareOriginTarget)
	: FRenderResource(InShaderPlatform)
	, ViewKey(InViewKey)
	, OcclusionQueryPool(RHICreateRenderQueryPool(RQT_Occlusion))
{
	ENQUEUE_RENDER_COMMAND(SceneViewStateAdddViewKey)(
		[ViewKey = ViewKey] (FRHICommandListBase&)
		{
			FSceneViewState_ActiveViewKeys.Add(ViewKey);
		});

	Scene = nullptr;
	OcclusionFrameCounter = 0;
	LastRenderTime = -FLT_MAX;
	MotionBlurTimeScale = 1.0f;
	MotionBlurTargetDeltaTime = 1.0f / 60.0f; // Start with a reasonable default of 60hz.
	PrevViewMatrixForOcclusionQuery.SetIdentity();
	PrevViewOriginForOcclusionQuery = FVector::ZeroVector;
#if !(UE_BUILD_SHIPPING || UE_BUILD_TEST)
	bIsFreezing = false;
	bIsFrozen = false;
	bIsFrozenViewMatricesCached = false;
#endif
	// Register this object as a resource, so it will receive device reset notifications.
	if ( IsInGameThread() )
	{
		BeginInitResource(this);
	}
	else
	{
		InitResource(FRHICommandListImmediate::Get());
	}
	CachedVisibilityChunk = NULL;
	CachedVisibilityHandlerId = INDEX_NONE;
	CachedVisibilityBucketIndex = INDEX_NONE;
	CachedVisibilityChunkIndex = INDEX_NONE;
	TemporalAASampleIndex = 0;
	FrameIndex = 0;
	OutputFrameIndex = 0;
	DistanceFieldTemporalSampleIndex = 0;
	
	// Sets the mipbias to invalid large number.
	MaterialTextureCachedMipBias = BIG_NUMBER;
	LandscapeCachedMipBias = BIG_NUMBER;

	bIsStereoView = false;

	bRoundRobinOcclusionEnabled = false;

	if (ShareOriginTarget)
	{
		GlobalDistanceFieldData = ShareOriginTarget->GlobalDistanceFieldData;
		ShareOriginViewKey = ShareOriginTarget->GetViewKey();
	}
	else
	{
		GlobalDistanceFieldData = new FPersistentGlobalDistanceFieldData;
		ShareOriginViewKey = ViewKey;
	}

	ShadowOcclusionQueryMaps.Empty(FOcclusionQueryHelpers::MaxBufferedOcclusionFrames);
	ShadowOcclusionQueryMaps.AddZeroed(FOcclusionQueryHelpers::MaxBufferedOcclusionFrames);	

	PreExposure = 1.f;
	bUpdateLastExposure = false;

	bLumenSceneDataAdded = false;
	LumenSurfaceCacheResolution = 1.0f;

	// OcclusionFeedback works only with mobile rendering atm
	if (IsMobilePlatform(InShaderPlatform))
	{
		extern int32 GOcclusionFeedback_Enable;
		if (GOcclusionFeedback_Enable != 0)
		{
			BeginInitResource(&OcclusionFeedback);
		}
	}

	Occlusion.LastOcclusionQueryArray.SetNumZeroed(FOcclusionQueryHelpers::MaxBufferedOcclusionFrames);

	ResetVolumetricFogState();
}

FSceneViewState::~FSceneViewState()
{
	check(IsInRenderingThread());
	FSceneViewState_ActiveViewKeys.Remove(ViewKey);

	CachedVisibilityChunk = NULL;
	ShadowOcclusionQueryMaps.Reset();

	HairStrandsViewStateData.Release();
	ShaderPrintStateData.Empty();

	if (Scene)
	{
		Scene->RemoveViewState_RenderThread(this);
	}
}

void FSceneViewState::ReleaseRHI()
{
	// FSceneViewState contains multiple sub-components that have GPU readback buffers which can have in-flight async copy
	// passes registered with RDG (e.g. AddEnqueueCopyPass), so we need to sync the execution tasks prior to releasing those buffers.
	FRDGBuilder::WaitForAsyncExecuteTask();

	EyeAdaptationManager.SafeRelease();
	SubstrateViewDebugData.SafeRelease();
	OcclusionFeedback.ReleaseResource();
	if (ACESTransformContexts.IsValid())
	{
		UE::Color::ACES::ReleaseTransformContextsRHI(*ACESTransformContexts);
	}
	CombineLUTSettingsCache.Reset();
	CombinedLUTRenderTarget.SafeRelease();
	InnerLUTRenderTarget.SafeRelease();
	bValidTonemappingLUT = false;
	bValidEyeAdaptationBuffer = false;
	ExposureCompensationCurveLUT = nullptr;
}

UE::Color::ACES::FTransformContexts* FSceneViewState::GetACESTransformContexts()
{
	if (!ACESTransformContexts.IsValid())
	{
		ACESTransformContexts = UE::Color::ACES::CreateTransformContexts();
	}

	return ACESTransformContexts.Get();
}


FScene::FPrimitiveSceneProxyType::FPrimitiveSceneProxyType(const FPrimitiveSceneProxy *PrimitiveSceneProxy) 
	: ProxyTypeHash(PrimitiveSceneProxy->GetTypeHash())
	, bIsAlwaysVisible(PrimitiveSceneProxy->IsAlwaysVisible())
{
}

void FScene::RemoveViewState_RenderThread(FSceneViewState* ViewState)
{
	for (int32 ViewStateIndex = 0; ViewStateIndex < ViewStates.Num(); ViewStateIndex++)
	{
		if (ViewStates[ViewStateIndex] == ViewState)
		{
			ViewStates.RemoveAt(ViewStateIndex);
			break;
		}
	}

	GetExtension<FLumenSceneExtension>().RemoveViewLumenSceneData_RenderThread(ViewState);

#if RHI_RAYTRACING
	{
		const uint32 ViewKey = ViewState->GetViewKey();
		RayTracingScene.RemoveView(ViewKey);
	}
#endif // RHI_RAYTRACING
}

void FScene::UpdateSceneSettings(AWorldSettings* WorldSettings)
{
	GetExtension<FDistanceFieldSceneExtension>().UpdateSceneSettings(*WorldSettings);
	GetExtension<FCapsuleShadowSceneExtension>().UpdateSceneSettings(*WorldSettings);
}

/**
 * Sets the FX system associated with the scene.
 */
void FScene::SetFXSystem( class FFXSystemInterface* InFXSystem )
{
	FXSystem = InFXSystem;
}

/**
 * Get the FX system associated with the scene.
 */
FFXSystemInterface* FScene::GetFXSystem()
{
	return FXSystem;
}

void FScene::UpdateParameterCollections(const TArray<FMaterialParameterCollectionInstanceResource*>& InParameterCollections)
{
	ENQUEUE_RENDER_COMMAND(UpdateParameterCollectionsCommand)(
		[this, InParameterCollections] (FRHICommandListBase&)
	{
		// Async RDG tasks can call FMaterialShader::SetParameters which touch material parameter collections.
		FRDGBuilder::WaitForAsyncExecuteTask();

		// The buffers themselves are created/updated by each instance's UpdateContents into this scene's store.
		// Here we only reconcile lifetime: drop the buffer for any StateId that no longer has a live instance.
		// This scene driven approach avoids the need for instance resources to remove their data from their
		// parent scene, preventing potential issues with unordered GC passes deleting the scene before the instance.
		TSet<FGuid> KeepIds;
		KeepIds.Reserve(InParameterCollections.Num());
		for (FMaterialParameterCollectionInstanceResource* InstanceResource : InParameterCollections)
		{
			if (InstanceResource)
			{
				KeepIds.Add(InstanceResource->GetId());
		}
		}

		ParameterCollections->RetainOnly(KeepIds);
	});
}

bool FScene::RequestGPUSceneUpdate(FPrimitiveSceneInfo& PrimitiveSceneInfo, EPrimitiveDirtyState PrimitiveDirtyState)
{
	return PrimitiveSceneInfo.RequestGPUSceneUpdate(PrimitiveDirtyState);
}

bool FScene::RequestUniformBufferUpdate(FPrimitiveSceneInfo& PrimitiveSceneInfo)
{
	return PrimitiveSceneInfo.RequestUniformBufferUpdate();
}

void FScene::UpdateCachedLightingChannelMask(FPrimitiveSceneInfo& PrimitiveSceneInfo)
{
	check(IsInRenderingThread());

	if (PrimitiveSceneInfo.IsIndexValid())
	{
		PrimitiveData.LightingChannelMask.MarkDirty(PrimitiveSceneInfo.GetSceneDataId());
	}
}

void FScene::ReloadNaniteFixedFunctionBins()
{
	if (auto MaterialsExtension = GetExtensionPtr<Nanite::FMaterialsSceneExtension>())
	{
		MaterialsExtension->ReloadNaniteFixedFunctionBins();
	}
}

SIZE_T FScene::GetSizeBytes() const
{
	return sizeof(*this)
		+ LightSceneData.GetAllocatedSize()
		+ GetExtension<FStaticMeshSceneExtension>().GetAllocatedSize()
		+ GetExtension<FHeightFogSceneExtension>().GetAllocatedSize()
		+ GetExtension<FWindSceneExtension>().GetAllocatedSize()
		+ GetExtension<FPrimitiveOctreeExtension>().GetAllocatedSize();
}

void FScene::OnWorldCleanup()
{
	UniformBuffers.Clear();
}

int32 FScene::GetMaxPersistentPrimitiveIndex() const 
{ 
	return PrimitiveData.GetMaxId(); 
}

/**
 * Verifies that a component is added to the proper scene
 *
 * @param Component Component to verify
 * @param World World who's scene the primitive is being attached to
 */
FORCEINLINE static void VerifyProperPIEScene(UObject* Component, UWorld* World)
{
	if (!Component || !World)
	{
		return;
	}

	checkfSlow(Component->GetOuter() == GetTransientPackage() ||
		(FPackageName::GetLongPackageAssetName(Component->GetOutermostObject()->GetPackage()->GetName()).StartsWith(PLAYWORLD_PACKAGE_PREFIX) == 
		FPackageName::GetLongPackageAssetName(World->GetPackage()->GetName()).StartsWith(PLAYWORLD_PACKAGE_PREFIX)),
		TEXT("The component %s was added to the wrong world's scene (due to PIE). The callstack should tell you why"), 
		*Component->GetFullName()
		);
}

void FPersistentUniformBuffers::Clear()
{
	for (auto& UniformBuffer : MobileDirectionalLightUniformBuffers)
	{
		UniformBuffer.SafeRelease();
	}
	MobileSkyReflectionUniformBuffer.SafeRelease();

	Initialize();
}

void FPersistentUniformBuffers::Initialize()
{
	FViewUniformShaderParameters ViewUniformBufferParameters;


	FMobileDirectionalLightShaderParameters MobileDirectionalLightShaderParameters = {};
	for (int32 Index = 0; Index < UE_ARRAY_COUNT(MobileDirectionalLightUniformBuffers); ++Index)
	{
		// UniformBuffer_SingleFrame here is an optimization as this buffer gets uploaded everyframe
		MobileDirectionalLightUniformBuffers[Index] = TUniformBufferRef<FMobileDirectionalLightShaderParameters>::CreateUniformBufferImmediate(MobileDirectionalLightShaderParameters, UniformBuffer_MultiFrame, EUniformBufferValidation::None);
	}

	const FMobileReflectionCaptureShaderParameters* DefaultMobileSkyReflectionParameters = (const FMobileReflectionCaptureShaderParameters*)GDefaultMobileReflectionCaptureUniformBuffer.GetContents();
	MobileSkyReflectionUniformBuffer = TUniformBufferRef<FMobileReflectionCaptureShaderParameters>::CreateUniformBufferImmediate(*DefaultMobileSkyReflectionParameters, UniformBuffer_MultiFrame, EUniformBufferValidation::None);
}

TSet<IPersistentViewUniformBufferExtension*> PersistentViewUniformBufferExtensions;

void FRendererModule::RegisterPersistentViewUniformBufferExtension(IPersistentViewUniformBufferExtension* Extension)
{
	PersistentViewUniformBufferExtensions.Add(Extension);
}

FScene::FScene(UWorld* InWorld, bool bInRequiresHitProxies, bool bInIsEditorScene, bool bCreateFXSystem)
:	FSceneInterface(InWorld ? InWorld->GetShaderPlatform() : GMaxRHIShaderPlatform)
,	World(InWorld)
,	FXSystem(nullptr)
,	SceneDataImpl(MakePimpl<FSceneDataImpl>())
,	PrimitiveData(SceneDataImpl->PrimitiveData)
,	LightSceneData(SceneDataImpl->LifetimeDomain)
,	bScenesPrimitivesNeedStaticMeshElementUpdate(false)
,	GPUScene(*this)
,	PrecomputedVisibilityHandler(NULL)
,	bRequiresHitProxies(bInRequiresHitProxies)
,	bIsEditorScene(bInIsEditorScene)
,	bIsEditorPreview(InWorld && InWorld->WorldType == EWorldType::EditorPreview)
,	bAllowLumenPrimitiveTrackingInPreview(InWorld && InWorld->AllowLumenPrimitiveTrackingInPreviewWorld())
,	NumUncachedStaticLightingInteractions(0)
,	NumUnbuiltReflectionCaptures(0)
,	GPUSkinCache(nullptr)
,	LegacySceneProxyFactory(MakePimpl<FLegacySceneProxyFactory>())
,	PersistentViewStateDebugFlags(0)
,	NumVisibleLights_AnyThread(0)
,	SceneFrameNumber(0)
,	SceneFrameNumberRenderThread(0)
,	bForceNoPrecomputedLighting(InWorld && InWorld->GetWorldSettings()->bForceNoPrecomputedLighting)
{
	// Populate the FSceneInterface exposed FScenePrimitiveDataEngine pointer to allow access outside the Renderer 
	InitializeScenePrimitiveDataEngineImpl(&PrimitiveData);

	// A scene can be created without a world, by a game that owns its scene directly. Then whatever the world would supply
	// below (FX system, skin cache, parameter collection instances, world settings) is left out or keeps its default.
	if (World)
	{
		FullWorldName = World->GetFullName();
		World->Scene = this;
		FeatureLevel = World->GetFeatureLevel();
		ShaderPlatform = World->GetShaderPlatform();
	}
	else
	{
		FullWorldName = TEXT("None");
		FeatureLevel = GMaxRHIFeatureLevel;
		ShaderPlatform = GMaxRHIShaderPlatform;
	}

	checkf((uint32)FeatureLevel < (uint32)ERHIFeatureLevel::Num, TEXT("World provided an invalid feature level (%d) to FScene."), FeatureLevel);
	checkf(ShaderPlatform != SP_NumPlatforms, TEXT("Invalid feature level %s for platform (max feature level %s)"), *LexToString(FeatureLevel), *LexToString(GMaxRHIFeatureLevel));

	InstanceCullingOcclusionQueryRenderer = new FInstanceCullingOcclusionQueryRenderer;

	// Covers the FX systems below and the scene extensions created with them.
	const UE::FX::SceneExtension::FNewSceneScope NewSceneScope;

	if (World)
	{
		if (World->FXSystem)
		{
			FFXSystemInterface::MarkPendingKill(World->FXSystem.Get());
		}

		if (bCreateFXSystem)
		{
			World->CreateFXSystem();
		}
		else
		{
			World->FXSystem = NULL;
			SetFXSystem(NULL);
		}
	}

	// Skinned meshes reach the skin cache through components, which a scene without a world never has.
	if (World && IsGPUSkinCacheAvailable(GetShaderPlatform()))
	{
		GPUSkinCache = new FGPUSkinCache(GetShaderPlatform(), World);
	}

	SkeletalMeshUpdater = new FSkeletalMeshUpdater(this, GPUSkinCache);

	ParameterCollections = new FMaterialParameterCollectionBufferStore();

	if (World)
	{
		World->UpdateParameterCollectionInstances(false, false);
	}

	FPersistentUniformBuffers* PersistentUniformBuffers = &UniformBuffers;
	ENQUEUE_RENDER_COMMAND(InitializeUniformBuffers)(
		[PersistentUniformBuffers] (FRHICommandListBase&)
	{
		PersistentUniformBuffers->Initialize();
	});

	// The render thread cannot reach the scene yet, so the initial mesh pass settings are assigned directly.
	MeshPassSettings_GameThread = FMeshPassSettings::Compute(GetShaderPlatform(), GetFeatureLevel());
	MeshPassSettings = MeshPassSettings_GameThread;

	// Make sure we initialize the SceneRenderExtensions last, when the rest of the scene is initialized
	SceneExtensions.Init(*this);

	// Seeds the extensions' world settings; the enqueued updates run before any render command for this scene.
	// Without a world the extensions keep their defaults, the values of the AWorldSettings constructor.
	if (World)
	{
		UpdateSceneSettings(World->GetWorldSettings());
	}

	// Every data array and TResource, including the extensions', is registered by now; anything registering later asserts.
	SceneDataImpl->LifetimeDomain.FinalizeRegistration();
}

FScene::~FScene()
{
#if 0 // if you have component that has invalid scene, try this code to see this is reason. 
	for (FThreadSafeObjectIterator Iter(UActorComponent::StaticClass()); Iter; ++Iter)
	{
		UActorComponent * ActorComp = CastChecked<UActorComponent>(*Iter);
		if (ActorComp->GetScene() == this)
		{
			UE_LOGF(LogRenderer, Log, "%ls's scene is going to get invalidated", *ActorComp->GetName());
		}
	}
#endif

	checkf(PrimitiveData.Num() == 0, TEXT("All primitives are expected to be removed before the scene is destroyed. Remaining primitives are likely to cause a memory leak."));

	delete InstanceCullingOcclusionQueryRenderer;

	// Unlink any view states from the scene
	for (FSceneViewState* ViewState : ViewStates)
	{
		check(ViewState->Scene == this);
		ViewState->Scene = nullptr;
	}
	ViewStates.Empty();


	delete GPUSkinCache;
	GPUSkinCache = nullptr;

	delete SkeletalMeshUpdater;
	SkeletalMeshUpdater = nullptr;

	delete ParameterCollections;
	ParameterCollections = nullptr;

}


void FScene::AddPrimitive(UPrimitiveComponent* Primitive)
{	
	// If the bulk reregister flag is set, add / remove will be handled in bulk by the FStaticMeshComponentBulkReregisterContext
	if (Primitive->bBulkReregister)
	{
		return;
	}
	BatchAddPrimitivesInternal(MakeArrayView(&Primitive, 1));
}

void FScene::AddPrimitive(FPrimitiveSceneDesc* Primitive)
{
	// If the bulk reregister flag is set, add / remove will be handled in bulk by the FStaticMeshComponentBulkReregisterContext
	if (Primitive->bBulkReregister)
	{
		return;
	}

	BatchAddPrimitivesInternal(MakeArrayView(&Primitive, 1));
}

void FScene::ProcessPendingPrimitiveAddToScene()
{
	check(IsInRenderingThread());
	SCOPED_NAMED_EVENT(FPrimitiveSceneInfo_AddToScene, FColor::Turquoise);
	
	// Temporary conversion to array of primitive scene infos.
	auto Filter = PrimitiveData.MakeFilter()
		.Dirty(PrimitiveData.PendingAddToScene);

	auto IdView = PrimitiveData.GetIdView(Filter);
	{
		SCOPED_NAMED_EVENT(FPrimitiveSceneInfo_AddToScene_UpdateBounds, FColor::Cyan);

		auto PrimitiveSceneProxies = PrimitiveData.PrimitiveSceneProxies.GetReadView();
		auto TransformsRW = PrimitiveData.Transforms.GetWriteView();
		auto PrimitiveBoundsRW = PrimitiveData.PrimitiveBounds.GetWriteView();
		auto PrimitiveFlagsCompactRW = PrimitiveData.PrimitiveFlagsCompact.GetWriteView();
		auto VisibilityIdsRW = PrimitiveData.VisibilityIds.GetWriteView();
		auto OcclusionFlagsRW = PrimitiveData.OcclusionFlags.GetWriteView();
		auto CustomOcclusionBoundsRW = PrimitiveData.CustomOcclusionBounds.GetWriteView();
		auto ComponentIdsRW = PrimitiveData.PrimitiveComponentIds.GetWriteView();
		auto PrimitiveSceneInfos = PrimitiveData.SceneInfos.GetReadView();

		for (SceneData::FPrimitiveId ScenePrimitiveId : IdView)
		{
			FPrimitiveSceneInfo* SceneInfo = PrimitiveSceneInfos[ScenePrimitiveId];
			FPrimitiveSceneProxy* Proxy = PrimitiveSceneProxies[ScenePrimitiveId];

			TransformsRW[ScenePrimitiveId] = Proxy->GetLocalToWorld();

			// Set bounds.
			FPrimitiveBounds& PrimitiveBounds = PrimitiveBoundsRW[ScenePrimitiveId];
			FBoxSphereBounds BoxSphereBounds = Proxy->GetBounds();
			PrimitiveBounds.BoxSphereBounds = BoxSphereBounds;
			PrimitiveBounds.MinDrawDistance = Proxy->GetMinDrawDistance();
			PrimitiveBounds.MaxDrawDistance = Proxy->GetMaxDrawDistance();
			PrimitiveBounds.MaxCullDistance = PrimitiveBounds.MaxDrawDistance;

			PrimitiveFlagsCompactRW[ScenePrimitiveId] = FPrimitiveFlagsCompact(Proxy);

			// Store precomputed visibility ID.
			int32 VisibilityBitIndex = Proxy->GetVisibilityId();
			FPrimitiveVisibilityId& VisibilityId = VisibilityIdsRW[ScenePrimitiveId];
			VisibilityId.ByteIndex = VisibilityBitIndex / 8;
			VisibilityId.BitMask = (1 << (VisibilityBitIndex & 0x7));

			// Store occlusion flags.
			UpdatePrimitiveOcclusionFlags(*this, ScenePrimitiveId, PrimitiveSceneProxies, OcclusionFlagsRW);

			// Store occlusion bounds.
			if (Proxy->HasCustomOcclusionBounds())
			{
				CustomOcclusionBoundsRW[ScenePrimitiveId] = Proxy->GetCustomOcclusionBounds();
			}

			// Store the component.
			ComponentIdsRW[ScenePrimitiveId] = SceneInfo->PrimitiveComponentId;
			PrimitiveComponentIdToInfoMap.Add(SceneInfo->PrimitiveComponentId, SceneInfo);
		}
	}

#if UE_WITH_PSO_PRECACHING
	{
		SCOPED_NAMED_EVENT(FPrimitiveSceneInfo_AddToScene_BoostAlwaysVisibleProxyPSOs, FColor::Silver);
		auto PrimitiveSceneProxies = PrimitiveData.PrimitiveSceneProxies.GetReadView();
		for (SceneData::FPrimitiveId ScenePrimitiveId : IdView)
		{
			FPrimitiveSceneProxy* Proxy = PrimitiveSceneProxies[ScenePrimitiveId];
			// If proxy is always visible then boost right now, because won't go over relevance path and won't be boosted otherwise
			if (Proxy->IsAlwaysVisible())
			{
				Proxy->BoostPrecachedPSORequestsOnDraw();
			}
		}
	}
#endif // UE_WITH_PSO_PRECACHING
}

template<class T> 	
void FScene::BatchAddPrimitivesInternal(TArrayView<T*> InPrimitives)
{
	check(InPrimitives.Num() > 0);

#if ENABLE_LOW_LEVEL_MEM_TRACKER
	// If detailed per-tag asset memory stats are active, don't batch primitives, so the memory tags can be independent
	if (FLowLevelMemTracker::Get().IsTagSetActive(ELLMTagSet::Assets) && InPrimitives.Num() > 1)
	{
		for (T* Primitive : InPrimitives)
		{
			BatchAddPrimitivesInternal(MakeArrayView(TArrayView<T*>(&Primitive, 1)));
		}
		return;
	}
#endif
	LLM_SCOPE_DYNAMIC_STAT_OBJECTPATH_FNAME(UE::StateStream::Primitive::Private::GetPrimitiveUObject(InPrimitives[0]) ? InPrimitives[0]->GetOutermost()->GetFName() : NAME_None, ELLMTagSet::Assets);
	LLM_SCOPE_DYNAMIC_STAT_OBJECTPATH_FNAME(UE::StateStream::Primitive::Private::GetPrimitiveUObject(InPrimitives[0]) ? FName(UPackage::StaticClass()->GetPathName()) : NAME_None, ELLMTagSet::AssetClasses);
	UE_TRACE_METADATA_SCOPE_ASSET_FNAME(NAME_None, UE::StateStream::Primitive::Private::GetPrimitiveUObject(InPrimitives[0]) ? FName(UPackage::StaticClass()->GetPathName()) : NAME_None,
		UE::StateStream::Primitive::Private::GetPrimitiveUObject(InPrimitives[0]) ? InPrimitives[0]->GetOutermost()->GetFName() : NAME_None);

	SCOPE_CYCLE_COUNTER(STAT_AddScenePrimitiveGT);

	// The entities bring the primitives to the renderer: FPrimitiveSceneExtension adds each one when it consumes its entity's creation. The
	// caller (UE::StateStream::Primitive::CreateSceneProxy) created them before and gives them their proxies after.
	struct FCreateCommand
	{
		FCreateCommand(
			FPrimitiveSceneProxy* InPrimitiveSceneProxy,
			FMatrix InRenderMatrix,
			FBoxSphereBounds InWorldBounds,
			FVector InAttachmentRootPosition,
			FBoxSphereBounds InLocalBounds,
			int32 InEntityIndex)
			: PrimitiveSceneProxy(InPrimitiveSceneProxy)
			, RenderMatrix(InRenderMatrix)
			, WorldBounds(InWorldBounds)
			, AttachmentRootPosition(InAttachmentRootPosition)
			, LocalBounds(InLocalBounds)
			, EntityIndex(InEntityIndex)
		{
		}

		FPrimitiveSceneProxy* PrimitiveSceneProxy;
		FMatrix RenderMatrix;
		FBoxSphereBounds WorldBounds;
		FVector AttachmentRootPosition;
		FBoxSphereBounds LocalBounds;
		/** The primitive's entity, whose creation the renderer adds the primitive from */
		int32 EntityIndex;
	};

	TArray<FCreateCommand, SceneRenderingAllocator> CreateCommands;
	CreateCommands.Reserve(InPrimitives.Num());

	for (T* Primitive : InPrimitives)
	{
		FPrimitiveSceneInfoData& SceneData = Primitive->GetSceneData();

		checkf(!Primitive->IsUnreachable(), TEXT("%s"), *Primitive->GetFullName());

		// Entity first: created before a proxy built here, which can write it (an instance data flush), and given the proxy after, in the same tick.
		const UE::StateStream::TStateStreamHandle<UE::StateStream::Primitive::FEntity>& StateStreamHandle = SceneData.GetStateStreamHandle();

		FPrimitiveSceneProxy* PrimitiveSceneProxy  = nullptr;

		// A proxy built here, which nothing else points to yet, rather than by its owner (a scene desc's producer)
		const bool bSceneBuiltProxy = Primitive->GetPrimitiveComponentInterface() && !Primitive->GetSceneProxy();
		if (bSceneBuiltProxy)
		{
			// No entity (nothing reads the primitive stream): nothing would ever add the proxy to the renderer nor delete it, so none is built.
			if (!StateStreamHandle.IsHandleValid())
			{
				continue;
			}

			// Lets constructor-time material proxy bakes (Nanite sections) register this component for a later elided-instance refresh.
			UE::MaterialInstance::FScopedRenderProxyDependent DependencyScope(Primitive->GetPrimitiveComponentInterface());
			PrimitiveSceneProxy = Primitive->GetPrimitiveComponentInterface()->CreateSceneProxy();
			check(SceneData.SceneProxy == PrimitiveSceneProxy); // CreateSceneProxy has access to the shared SceneData and should set it properly
		}
		else
		{
			check(!Primitive->ShouldRecreateProxyOnUpdateTransform()); // recreating proxies when updating the transform requires a IPrimitiveComponentInterface
			PrimitiveSceneProxy = Primitive->GetSceneProxy();
#if UE_TEST_MATERIAL_PROXY_ELISION
			// Owner-constructed proxy: a material instance fallback baked during its construction has no registered dependent and would never refresh.
			ensureMsgf(!PrimitiveSceneProxy || !PrimitiveSceneProxy->DidConstructionBakeUntrackedMaterialFallback(),
				TEXT("Scene proxy %s was constructed without a UE::MaterialInstance::FScopedRenderProxyDependent scope and baked a proxy-less material instance's fallback proxy; it cannot be refreshed when that instance materializes."),
				*PrimitiveSceneProxy->GetResourceName().ToString());
#endif
		}
	
		if(!PrimitiveSceneProxy)
		{
			// Primitives which don't have a proxy are irrelevant to the scene manager. The caller releases their entity in the tick that created it.
			continue;
		}

		FMatrix RenderMatrix = Primitive->GetRenderMatrix();
		FBoxSphereBounds WorldBounds = Primitive->Bounds;

		UE::StateStream::Primitive::Private::CheckAndSanitizeBounds(WorldBounds, Primitive);

		// A proxy built here always has its entity (none is built without). Its owner keeps pointers to a proxy it built, which deleting it here
		// would leave dangling: UE::StateStream::Primitive::CreateSceneProxy builds none without an entity, so stop rather than corrupt memory.
		checkf(StateStreamHandle.IsHandleValid(), TEXT("No state stream entity for the primitive %s, whose proxy its owner built"), *Primitive->GetName());

		// Create the primitive scene info.
		FPrimitiveSceneInfo* PrimitiveSceneInfo = new FPrimitiveSceneInfo(Primitive, this);
		PrimitiveSceneProxy->PrimitiveSceneInfo = PrimitiveSceneInfo;

		// The values the caller writes to the entity next: the renderer only sets the transform again if it changes before the primitive is added.
		CreateCommands.Emplace(
			PrimitiveSceneProxy,
			RenderMatrix,
			WorldBounds,
			Primitive->GetActorPositionForRenderer(),
			Primitive->GetLocalBounds(),
			int32(SceneData.GetStateStreamHandle().GetEntityIndex())
		);

		INC_DWORD_STAT_BY( STAT_GameToRendererMallocTotal, PrimitiveSceneProxy->GetMemoryFootprint() + PrimitiveSceneInfo->GetMemoryFootprint() );

		// Verify the primitive is valid
		VerifyProperPIEScene(UE::StateStream::Primitive::Private::GetPrimitiveUObject(Primitive), World);

		FSimpleStreamableAssetManager::Register(Primitive->GetPrimitiveComponentInterface(), PrimitiveSceneProxy, RenderMatrix, WorldBounds);

		// Increment the attachment counter, the primitive is about to be attached to the scene.
		SceneData.AttachmentCounter.Increment();
	}

	if (!CreateCommands.IsEmpty())
	{
		// A render command, in order with the ones the producer sends the new proxy next, which expect its resources. The transform is
		// set first, as the resources may be built from it. The renderer adds the primitive when it consumes the entity
		// (FPrimitiveSceneExtension::BeginUpdateScenePrimitives).
		ENQUEUE_RENDER_COMMAND(AddPrimitiveCommand)(
			[this, CreateCommands = MoveTemp(CreateCommands)](FRHICommandListBase& RHICmdList)
		{
			FPrimitiveSceneExtension& PrimitiveExtension = GetExtension<FPrimitiveSceneExtension>();
			for (const FCreateCommand& Command : CreateCommands)
			{
				FScopeCycleCounter Context(Command.PrimitiveSceneProxy->GetStatId());
				Command.PrimitiveSceneProxy->SetTransform(RHICmdList, Command.RenderMatrix, Command.WorldBounds, Command.LocalBounds, Command.AttachmentRootPosition);
				Command.PrimitiveSceneProxy->CreateRenderThreadResources(RHICmdList);
				PrimitiveExtension.AddCreateCommand(Command.EntityIndex);
			}
		});
	}
}

void FScene::BatchAddPrimitives(TArrayView<UPrimitiveComponent*> InPrimitives)
{
	BatchAddPrimitivesInternal(InPrimitives);
}

void FScene::BatchAddPrimitives(TArrayView<FPrimitiveSceneDesc*> InPrimitives)
{
	BatchAddPrimitivesInternal(InPrimitives);
}

void FScene::UpdatePrimitivesIsDrawn_RenderThread(TArrayView<FPrimitiveSceneProxy*> InPrimitiveSceneProxies, bool bInIsDrawn)
{
	check(IsInRenderingThread());

	auto IsDrawnChangedRW = PrimitiveData.IsDrawnChanged.GetWriteView();
	for (FPrimitiveSceneProxy* PrimitiveSceneProxy : InPrimitiveSceneProxies)
	{
		if ((PrimitiveSceneProxy->IsDrawnInGame() != PrimitiveSceneProxy->IsDrawnInEditor()) || (PrimitiveSceneProxy->IsDrawnInGame() != bInIsDrawn))
		{
			FPrimitiveSceneInfo* PrimitiveSceneInfo = PrimitiveSceneProxy->GetPrimitiveSceneInfo();
			const bool bPrimitiveIndexValid = PrimitiveSceneInfo->IsIndexValid();
			check(bPrimitiveIndexValid);

			PrimitiveSceneProxy->SetIsDrawn_RenderThread(bInIsDrawn);

			if (bPrimitiveIndexValid)
			{
				IsDrawnChangedRW.MarkDirty(PrimitiveSceneInfo->GetSceneDataId());
			}
		}
	}
}

void FScene::UpdatePrimitiveSelectedState_RenderThread(const FPrimitiveSceneInfo* PrimitiveSceneInfo, bool bIsSelected)
{
	check(IsInParallelRenderingThread());

#if WITH_EDITOR
	if (PrimitiveSceneInfo)
	{
		if (FEditorSceneDataExtension* EditorSceneData = GetExtensionPtr<FEditorSceneDataExtension>())
		{
			EditorSceneData->UpdatePrimitiveSelectedState(PrimitiveSceneInfo, bIsSelected);
		}
	}
#endif // WITH_EDITOR
}

FPrimitiveSceneInfo* FScene::GetPrimitiveSceneInfo(int32 PrimitiveIndex) const
{
	return GetPrimitiveSceneInfo(SceneData::FPrimitiveId{PrimitiveIndex});
}

FPrimitiveSceneInfo* FScene::GetPrimitiveSceneInfo(FPrimitiveComponentId PrimitiveId) const
{
	FPrimitiveSceneInfo* const* Found = PrimitiveComponentIdToInfoMap.Find(PrimitiveId);
	return Found ? *Found : nullptr;
}

FPrimitiveSceneInfo* FScene::GetPrimitiveSceneInfo(const SceneData::FPrimitiveId& ScenePrimitiveId) const
{
	return PrimitiveData.IsValidIndex(ScenePrimitiveId) ? PrimitiveData.SceneInfos[ScenePrimitiveId] : nullptr;
}

/** The entity of a primitive whose release reaches no stream, INDEX_NONE otherwise: released once the world's state stream subsystem
 *  deinitialized, which no scene update will consume, so the remove command takes the primitive out (RemoveStreamlessPrimitive). */
static int32 GetStreamlessIndex(const UE::StateStream::TStateStreamHandle<UE::StateStream::Primitive::FEntity>& EntityHandle)
{
	return EntityHandle.IsHandleValid() && !EntityHandle.GetStateStream() ? int32(EntityHandle.GetEntityIndex()) : INDEX_NONE;
}

void FScene::BatchRemovePrimitives(TConstArrayView<FPrimitiveProxyRelease> InPrimitives)
{
	SCOPE_CYCLE_COUNTER(STAT_RemoveScenePrimitiveGT);

	struct FRemoveCommand
	{
		FPrimitiveSceneProxy* SceneProxy;
		FAttachmentCounter* AttachmentCounter;
		/** See GetStreamlessIndex */
		int32 StreamlessIndex;
	};

	TArray<FRemoveCommand, SceneRenderingAllocator> RemoveCommands;
	RemoveCommands.Reserve(InPrimitives.Num());
	for (const FPrimitiveProxyRelease& Release : InPrimitives)
	{
		// The renderer takes the primitive out when it consumes the release, after the command below destroyed its resources: the caller
		// (UE::StateStream::Primitive::ReleaseSceneProxy) releases the entity after this, in its write scope, which a scene update's seal and
		// enqueue wait for (ENQUEUE_SCENE_UPDATE).
		if (Release.SceneProxy)
		{
			RemoveCommands.Add({ Release.SceneProxy, Release.AttachmentCounter, GetStreamlessIndex(Release.EntityHandle) });
		}
	}

	if (!RemoveCommands.IsEmpty())
	{
		// A render command, so the resources are destroyed in order with the producer's next render commands, which may expect it (an asset
		// rebuilding its render data), and the attachment counter drops without waiting for a scene update.
		ENQUEUE_RENDER_COMMAND(FRemovePrimitiveCommand)(
			[this, RemoveCommands = MoveTemp(RemoveCommands)](FRHICommandListBase&)
		{
			FPrimitiveSceneExtension& PrimitiveExtension = GetExtension<FPrimitiveSceneExtension>();
			for (const FRemoveCommand& Command : RemoveCommands)
			{
				// A component's registration was cleared with its own handle when its proxy was taken, on the game thread: this finds it gone.
				FSimpleStreamableAssetManager::Unregister(nullptr, Command.SceneProxy);

				Command.SceneProxy->DestroyRenderThreadResources();
				// Its owner may free the scene data once this command ran: the scene info, removed at the next update, keeps no pointer to it
				if (FPrimitiveSceneInfo* PrimitiveSceneInfo = Command.SceneProxy->GetPrimitiveSceneInfo())
				{
					PrimitiveSceneInfo->SceneData = nullptr;
				}
				if (Command.StreamlessIndex != INDEX_NONE)
				{
					PrimitiveExtension.RemoveStreamlessPrimitive(*Command.SceneProxy, Command.StreamlessIndex);
				}
				if (Command.AttachmentCounter)
				{
					Command.AttachmentCounter->Decrement();
				}
			}
		});
	}
}

void FScene::ReleasePrimitive(UPrimitiveComponent* PrimitiveComponent)
{
	// Check if this components was already bulk released on the render side
	if (PrimitiveComponent->bBulkReregister)
	{
		return;
	}
	BatchReleasePrimitives(MakeArrayView(&PrimitiveComponent, 1));
}

void FScene::ReleasePrimitive(FPrimitiveSceneDesc* Primitive)
{
	// Check if this components was already bulk released on the render side
	if (Primitive->bBulkReregister)
	{
		return;
	}
	BatchReleasePrimitives(MakeArrayView(&Primitive, 1));
}

template<class T> 	
void FScene::BatchReleasePrimitivesInternal(TArrayView<T*> InPrimitives)
{
	// Send a command to the rendering thread to clean up any state dependent on this primitive
	FScene* Scene = this;
	TArray<FPrimitiveComponentId, TInlineAllocator<1>> ReleaseComponentIds;
	ReleaseComponentIds.SetNumUninitialized(InPrimitives.Num());

	for (int32 ComponentIndex = 0; ComponentIndex < InPrimitives.Num(); ComponentIndex++)
	{
		ReleaseComponentIds[ComponentIndex] = InPrimitives[ComponentIndex]->GetPrimitiveSceneId();
	}

	ENQUEUE_RENDER_COMMAND(FReleasePrimitiveCommand)(
		[Scene, ReleaseComponentIds = MoveTemp(ReleaseComponentIds)] (FRHICommandListBase&)
		{
			FIndirectLightingSceneExtension* IndirectLightingExtension = Scene->GetExtensionPtr<FIndirectLightingSceneExtension>();
			FVelocitySceneExtension* VelocityExtension = Scene->GetExtensionPtr<FVelocitySceneExtension>();
			for (FPrimitiveComponentId PrimitiveComponentId : ReleaseComponentIds)
			{
				if (IndirectLightingExtension)
				{
					// Free the space in the indirect lighting cache
					IndirectLightingExtension->GetCache().ReleasePrimitive(PrimitiveComponentId);
				}

				if (VelocityExtension)
				{
					// Free scene state that is keyed by component identity.
					VelocityExtension->ReleaseComponent(PrimitiveComponentId);
				}
			}
		});
}

void FScene::BatchReleasePrimitives(TArrayView<UPrimitiveComponent*> InPrimitives)
{
	BatchReleasePrimitivesInternal(InPrimitives);
}

void FScene::BatchReleasePrimitives(TArrayView<FPrimitiveSceneDesc*> InPrimitives)
{
	BatchReleasePrimitivesInternal(InPrimitives);
}

void FScene::AssignAvailableShadowMapChannelForLight(FLightSceneInfo* LightSceneInfo)
{
	FDynamicShadowMapChannelBindingHelper Helper;
	check(LightSceneInfo && LightSceneInfo->Proxy);

	// For lights with static shadowing, only check for lights intersecting the preview channel if any.
	if (LightSceneInfo->Proxy->HasStaticShadowing())
	{
		Helper.DisableAllOtherChannels(LightSceneInfo->GetDynamicShadowMapChannel());

		// If this static shadowing light does not need a (preview) channel, skip it.
		if (!Helper.HasAnyChannelEnabled())
		{
			return;
		}
	}
	else if (LightSceneInfo->Proxy->GetLightType() == LightType_Directional)
	{
		// The implementation of forward lighting in ShadowProjectionPixelShader.usf does not support binding the directional light to channel 3.
		// This is related to the USE_FADE_PLANE feature that encodes the CSM blend factor the alpha channel.
		Helper.DisableChannel(3);
	}
	else if (IsMobilePlatform(GetShaderPlatform()))
	{
		if (!IsStaticLightingAllowed())
		{
			// Mobile shaders compiled without static lighting read directional light shadows from channel 0
			Helper.DisableChannel(0);
		}

		if (!IsMobileDeferredShadingEnabled(GetShaderPlatform()))
		{
			// The mobile base pass reads three channels of the shadow mask
			Helper.DisableChannel(3);
		}
	}

	Helper.UpdateAvailableChannels(*this, LightSceneInfo);

	const int32 NewChannelIndex = Helper.GetBestAvailableChannel();
	if (NewChannelIndex != INDEX_NONE)
	{
		// Unbind the channels previously allocated to lower priority lights.
		for (FLightSceneInfo* OtherLight : Helper.GetLights(NewChannelIndex))
		{
			OtherLight->SetDynamicShadowMapChannel(INDEX_NONE);
		}

		LightSceneInfo->SetDynamicShadowMapChannel(NewChannelIndex);

		// Try to assign new channels to lights that were just unbound.
		// Sort the lights so that they only get inserted once (prevents recursion).
		Helper.SortLightByPriority(NewChannelIndex);
		for (FLightSceneInfo* OtherLight : Helper.GetLights(NewChannelIndex))
		{
			AssignAvailableShadowMapChannelForLight(OtherLight);
		}
	}
	else
	{
		LightSceneInfo->SetDynamicShadowMapChannel(INDEX_NONE);
		OverflowingDynamicShadowedLights.AddUnique(LightSceneInfo->Proxy->GetOwnerNameOrLabel());
	}
}

void FScene::AddLightSceneInfo_RenderThread(FLightSceneInfo* LightSceneInfo)
{
	SCOPE_CYCLE_COUNTER(STAT_AddSceneLightTime);

	check(LightSceneInfo->bVisible);

	// Add the light to the light list.
	const FLightSceneInfoCompact& LightSceneInfoCompact = LightSceneData.LightSceneInfoCompact[LightSceneInfo->Id];
	const ELightComponentType LightType = ELightComponentType(LightSceneInfoCompact.LightType);
	const bool bDirectionalLight = LightType == LightType_Directional;

	if (bDirectionalLight)
	{
		DirectionalLights.Add(LightSceneInfo);
	}

	if (bDirectionalLight &&
		// Only use a stationary or movable light
		!(LightSceneInfo->Proxy->HasStaticLighting() 
		// if it is a Static DirectionalLight and the light has not been built, add it to MobileDirectionalLights for mobile preview.
		&& LightSceneInfo->IsPrecomputedLightingValid())
		)
	{
		if (GetExtension<FDirectionalLightSceneExtension>().AddLight(LightSceneInfo))
		{
			bScenesPrimitivesNeedStaticMeshElementUpdate = true;
		}
	}

	// Register rect. light texture
	if (LightType == LightType_Rect)
	{
		FRectLightSceneProxy* RectProxy = (FRectLightSceneProxy*)LightSceneInfo->Proxy;
		RectProxy->RectAtlasId = RectLightAtlas::AddTexture(ShaderPlatform, RectProxy->SourceTextureHandle.ResolveTexture(), RectProxy->SourceTextureScaleOffset);
	}

	// Register IES texture
	if (const FLightProfileRenderHandle IESTexture = LightSceneInfo->Proxy->GetIESTextureHandle(); IESTexture.IsValid())
	{
		LightSceneInfo->Proxy->IESAtlasId = IESAtlas::AddTexture(IESTexture.ResolveTexture());
	}

	if (IsMobilePlatform(ShaderPlatform) && LightSceneInfo->Proxy->CastsDynamicShadow())
	{
		// Directional light shadows can be projected into the screen space shadow mask at runtime, shaders compiled without static lighting read them from channel 0
		// Local light shadows need a channel when they are projected into the mask
		const bool bLocalLightShadows = (LightType == LightType_Spot) ? IsMobileMovableSpotlightShadowsEnabled(ShaderPlatform) : (LightType == LightType_Point && FReadOnlyCVARCache::EnablePointLightShadows(ShaderPlatform));
		const bool bLocalLightUsesShadowMask = !bDirectionalLight && bLocalLightShadows && GetMobileLocalLightShadowMethod(ShaderPlatform) == EMobileLocalLightShadowMethod::ShadowMask;
		const bool bUsesShadowMaskChannel = IsStaticLightingAllowed() ? (bDirectionalLight || MobileUsesShadowMaskTexture(ShaderPlatform)) : bLocalLightUsesShadowMask;
		if (bUsesShadowMaskChannel)
		{
			AssignAvailableShadowMapChannelForLight(LightSceneInfo);
		}
		else
		{
			// Mobile deferred and forward use single channel for shadows
			LightSceneInfo->SetDynamicShadowMapChannel(0);
		}
	}
	else if (IsForwardShadingEnabled(ShaderPlatform) && (LightSceneInfo->Proxy->CastsDynamicShadow() || LightSceneInfo->Proxy->GetLightFunctionMaterial()))
	{
		AssignAvailableShadowMapChannelForLight(LightSceneInfo);
	}

	GetExtension<FSkyAtmosphereSceneExtension>().ProcessAtmosphereLightAddition_RenderThread(LightSceneInfo);

	InvalidatePathTracedOutput();

	// Add the light to the scene.
	LightSceneInfo->AddToScene();
}

bool FScene::HasAnyLights() const
{
	check(IsInGameThread());

	const bool bAnyVisibleLights = AutoRTFM::Open([&]
	{
		return NumVisibleLights_AnyThread > 0;
	});

	return bAnyVisibleLights;
}

void FScene::UpdateSkyCaptureContents(const USkyLightComponent* CaptureComponent, bool bCaptureEmissiveOnly, UTextureCube* SourceCubemap, const TRefCountPtr<FSkyLightCaptureResult>& OutResult, const TRefCountPtr<FSkyLightColorScale>& OutColorScale, TArray<FFloat16Color>* OutRadianceMap)
{
	GetExtension<FReflectionEnvironmentSceneExtension>().UpdateSkyCaptureContents(CaptureComponent, bCaptureEmissiveOnly, SourceCubemap, OutResult, OutColorScale, OutRadianceMap);
}

bool FScene::HasAtmosphereLightRequiringLightingBuild() const
{
	return GetExtension<FSkyAtmosphereSceneExtension>().HasAtmosphereLightRequiringLightingBuild();
}

void FScene::SetPhysicsField(FPhysicsFieldSceneProxy* PhysicsFieldSceneProxy)
{
	GetExtension<FPhysicsFieldSceneExtension>().SetPhysicsField(PhysicsFieldSceneProxy);
}

void FScene::ResetPhysicsField()
{
	GetExtension<FPhysicsFieldSceneExtension>().ResetPhysicsField();
}

void FScene::SetSceneUniformsNoRenderer(const FScene* Scene, FSceneUniformBuffer& SceneUniforms)
{
	SceneUniforms.Set(SceneUB::PhysicsField, FPhysicsFieldSceneExtension::GetSceneParameters(Scene));
	SceneUniforms.Set(SceneUB::SkyLight, FReflectionEnvironmentSceneExtension::GetSceneParameters(Scene));
	SceneUniforms.Set(SceneUB::DirectionalLight, FDirectionalLightSceneExtension::GetSceneParameters(Scene));
	SceneUniforms.Set(SceneUB::VolumetricLightmap, FVolumetricLightmapSceneExtension::GetSceneParameters(Scene));
}

void FScene::AddHairStrands(FHairStrandsInstance* Proxy)
{
	GetExtension<FHairStrandsSceneExtension>().Add(Proxy);
}

void FScene::RemoveHairStrands(FHairStrandsInstance* Proxy)
{
	GetExtension<FHairStrandsSceneExtension>().Remove(Proxy);
}

IAnimBankTransformProvider* FScene::GetAnimBankTransformProvider()
{
	return SceneExtensions.GetExtensionPtr<FAnimBankTransformProvider>();
}

IAnimRuntimeTransformProvider* FScene::GetAnimRuntimeTransformProvider()
{
	return SceneExtensions.GetExtensionPtr<FAnimRuntimeTransformProvider>();
}

IAnimSequenceTransformProvider* FScene::GetAnimSequenceTransformProvider()
{
	return SceneExtensions.GetExtensionPtr<FAnimSequenceTransformProvider>();
}

ISkinningSceneExtension* FScene::GetSkinningSceneExtension()
{
	return SceneExtensions.GetExtensionPtr<FSkinningSceneExtension>();
}

void FScene::GetComputeTaskWorkers(TArray<IComputeTaskWorker*>& OutWorkers) const
{
	GetExtension<FComputeTaskSceneExtension>().GetComputeTaskWorkers(OutWorkers);
}

void FScene::GetLightIESAtlasSlot(const FLightSceneProxy* Proxy, FLightRenderParameters* Out)
{
	if (Proxy)
	{
		//check(!IsInGameThread());
		Out->IESAtlasIndex = IESAtlas::GetAtlasSlot(Proxy->IESAtlasId);
	}
}

void FScene::GetRectLightAtlasSlot(const FRectLightSceneProxy* Proxy, FLightRenderParameters* Out)
{
	if (Proxy)
	{
		//check(IsInRenderingThread());
		const RectLightAtlas::FAtlasSlotDesc Slot = RectLightAtlas::GetAtlasSlot(Proxy->RectAtlasId);
		Out->RectLightAtlasUVOffset = Slot.UVOffset;
		Out->RectLightAtlasUVScale = Slot.UVScale;
		Out->RectLightAtlasMaxLevel = Slot.MaxMipLevel;
	}
}

void FScene::AddReflectionCapture(UReflectionCaptureComponent* Component)
{
	GetExtension<FReflectionEnvironmentSceneExtension>().AddReflectionCapture(Component);
}

void FScene::RemoveReflectionCapture(UReflectionCaptureComponent* Component)
{
	GetExtension<FReflectionEnvironmentSceneExtension>().RemoveReflectionCapture(Component);
}

void FScene::UpdateBakedReflectionCaptureTransform(UReflectionCaptureComponent* Component)
{
	GetExtension<FReflectionEnvironmentSceneExtension>().UpdateBakedReflectionCaptureTransform(Component);
}

void FScene::ReleaseReflectionCubemap(UReflectionCaptureComponent* CaptureComponent)
{
	GetExtension<FReflectionEnvironmentSceneExtension>().ReleaseReflectionCubemap(CaptureComponent);
}

void FScene::RegisterAmbientLightingVolumeCapture(UAmbientLightingVolumeComponent& Component)
{
	GetExtension<FReflectionEnvironmentSceneExtension>().RegisterAmbientLightingVolumeCaptureGT(Component);
}

void FScene::UnregisterAmbientLightingVolumeCapture(UAmbientLightingVolumeComponent& Component)
{
	GetExtension<FReflectionEnvironmentSceneExtension>().UnregisterAmbientLightingVolumeCaptureGT(Component);
}

void FScene::AddPrecomputedLightVolume(const FPrecomputedLightVolume* Volume)
{
	FScene* Scene = this;

	ENQUEUE_RENDER_COMMAND(AddVolumeCommand)(
		[Scene, Volume] (FRHICommandListBase&)
		{
			if (FIndirectLightingSceneExtension* IndirectLightingExtension = Scene->GetExtensionPtr<FIndirectLightingSceneExtension>())
			{
				IndirectLightingExtension->AddPrecomputedLightVolume(Volume);
			}
		});
}

void FScene::RemovePrecomputedLightVolume(const FPrecomputedLightVolume* Volume)
{
	FScene* Scene = this; 

	ENQUEUE_RENDER_COMMAND(RemoveVolumeCommand)(
		[Scene, Volume] (FRHICommandListBase&)
		{
			if (FIndirectLightingSceneExtension* IndirectLightingExtension = Scene->GetExtensionPtr<FIndirectLightingSceneExtension>())
			{
				IndirectLightingExtension->RemovePrecomputedLightVolume(Volume);
			}
		});
}

bool FScene::HasPrecomputedVolumetricLightmap_RenderThread() const
{
	return FVolumetricLightmapSceneExtension::HasVolumetricLightmap(this);
}

void FScene::AddPrecomputedVolumetricLightmap(const FPrecomputedVolumetricLightmap* Volume, bool bIsPersistentLevel)
{
	GetExtension<FVolumetricLightmapSceneExtension>().AddPrecomputedVolumetricLightmap(Volume, bIsPersistentLevel);
}

void FScene::RemovePrecomputedVolumetricLightmap(const FPrecomputedVolumetricLightmap* Volume)
{
	GetExtension<FVolumetricLightmapSceneExtension>().RemovePrecomputedVolumetricLightmap(Volume);
}

void FScene::AddRuntimeVirtualTexture(URuntimeVirtualTextureComponent* Component)
{
	if (Component->SceneProxy == nullptr)
	{
		Component->SceneProxy = new FRuntimeVirtualTextureSceneProxy(Component);

		FScene* Scene = this;
		FRuntimeVirtualTextureSceneProxy* SceneProxy = Component->SceneProxy;

		ENQUEUE_RENDER_COMMAND(AddRuntimeVirtualTextureCommand)(
			[Scene, SceneProxy] (FRHICommandListBase&)
		{
			if (FRuntimeVirtualTextureSceneExtension* Extension = Scene->GetExtensionPtr<FRuntimeVirtualTextureSceneExtension>())
			{
				Extension->AddProxy(SceneProxy);
			}
		});
	}
	else
	{
		// This is a component update.
		// Delete old proxy and add new one on the render thread.
		FRuntimeVirtualTextureSceneProxy* SceneProxyToRemove = Component->SceneProxy;
		SceneProxyToRemove->Release();

		Component->SceneProxy = new FRuntimeVirtualTextureSceneProxy(Component);

		FScene* Scene = this;
		FRuntimeVirtualTextureSceneProxy* SceneProxyToAdd = Component->SceneProxy;

		ENQUEUE_RENDER_COMMAND(UpdateRuntimeVirtualTextureCommand)(
			[Scene, SceneProxyToAdd, SceneProxyToRemove] (FRHICommandListBase&)
		{
			if (FRuntimeVirtualTextureSceneExtension* Extension = Scene->GetExtensionPtr<FRuntimeVirtualTextureSceneExtension>())
			{
				Extension->UpdateProxy(SceneProxyToAdd, SceneProxyToRemove);
			}
			else
			{
				delete SceneProxyToRemove;
			}
		});
	}
}

void FScene::RemoveRuntimeVirtualTexture(URuntimeVirtualTextureComponent* Component)
{
	FRuntimeVirtualTextureSceneProxy* SceneProxy = Component->SceneProxy;
	if (SceneProxy != nullptr)
	{
		// Release now but defer any deletion to the render thread
		Component->SceneProxy->Release();
		Component->SceneProxy = nullptr;

		FScene* Scene = this;
		ENQUEUE_RENDER_COMMAND(RemoveRuntimeVirtualTextureCommand)(
			[Scene, SceneProxy] (FRHICommandListBase&)
		{
			if (FRuntimeVirtualTextureSceneExtension* Extension = Scene->GetExtensionPtr<FRuntimeVirtualTextureSceneExtension>())
			{
				Extension->RemoveProxy(SceneProxy);
			}
			else
			{
				delete SceneProxy;
			}
		});
	}
}

void FScene::GetRuntimeVirtualTextureHidePrimitiveMask(uint8& bHideMaskEditor, uint8& bHideMaskGame) const
{
	bHideMaskEditor = 0;
	bHideMaskGame = 0;

	if (const FRuntimeVirtualTextureSceneExtension* Extension = GetExtensionPtr<FRuntimeVirtualTextureSceneExtension>())
	{
		Extension->GetHidePrimitiveMask(bHideMaskEditor, bHideMaskGame);
	}
}

void FScene::InvalidateRuntimeVirtualTexture(URuntimeVirtualTextureComponent* Component, FBoxSphereBounds const& WorldBounds, EVTInvalidatePriority InvalidatePriority)
{
	if (Component->SceneProxy != nullptr)
	{
		FRuntimeVirtualTextureSceneProxy* SceneProxy = Component->SceneProxy;
		ENQUEUE_RENDER_COMMAND(InvalidateRuntimeVirtualTextureCommand)(
			[SceneProxy, WorldBounds, InvalidatePriority] (FRHICommandListBase&)
		{
			SceneProxy->Dirty(WorldBounds, InvalidatePriority);
		});
	}
}

void FScene::RequestPreloadRuntimeVirtualTexture(class URuntimeVirtualTextureComponent* Component, FBoxSphereBounds const& WorldBounds, int32 Level)
{
	if (Component->SceneProxy != nullptr)
	{
		FRuntimeVirtualTextureSceneProxy* SceneProxy = Component->SceneProxy;
		ENQUEUE_RENDER_COMMAND(PreloadRuntimeVirtualTextureCommand)(
			[SceneProxy, WorldBounds, Level](FRHICommandListBase&)
		{
			SceneProxy->RequestPreload(WorldBounds, Level);
		});
	}
}

void FScene::InvalidatePathTracedOutput(PathTracing::EInvalidateReason InvalidateReason)
{
	GetExtension<FPathTracingSceneExtension>().Invalidate(InvalidateReason);
}

void FScene::InvalidateLumenSurfaceCache_GameThread(UPrimitiveComponent* Component)
{
	check(IsInGameThread());

	if (Component->SceneProxy)
	{
		ENQUEUE_RENDER_COMMAND(InvalidateLumenSurfaceCacheCmd)(
			[this, PrimitiveSceneProxy = Component->SceneProxy] (FRHICommandListBase&)
		{
			if (PrimitiveSceneProxy && PrimitiveSceneProxy->GetPrimitiveSceneInfo())
			{
				GetExtension<FLumenSceneExtension>().InvalidateSurfaceCacheForPrimitive(PrimitiveSceneProxy->GetPrimitiveSceneInfo());
			}
		});
	}
}

bool FScene::GetPreviousLocalToWorld(const FPrimitiveSceneInfo* PrimitiveSceneInfo, FMatrix& OutPreviousLocalToWorld) const
{
	return GetExtension<FVelocitySceneExtension>().GetComponentPreviousLocalToWorld(PrimitiveSceneInfo->PrimitiveComponentId, OutPreviousLocalToWorld);
}

void FScene::StartFrame()
{
	GetExtension<FVelocitySceneExtension>().StartFrame();
}

void FScene::GetPrimitiveUniformShaderParameters_RenderThread(const FPrimitiveSceneInfo* PrimitiveSceneInfo, bool& bHasPrecomputedVolumetricLightmap, FMatrix& PreviousLocalToWorld, int32& SingleCaptureIndex, bool& bOutputVelocity) const 
{
	SCOPED_NAMED_EVENT(GetPrimitiveUniformShaderParameters_RenderThread, FColor::Yellow);

	// NOTE: The logic here is duplicated in BuildPrimitiveUniformShaderParameters_RenderThread since that allows reordering the logic to avoid transform copies & needlessly setting Builder.PreviousLocalToWorld - which avoids 
	//       a matrix inverse.
	const FMatrix LocalToWorld = PrimitiveSceneInfo->Proxy->GetLocalToWorld();
	PreviousLocalToWorld = LocalToWorld;
	bOutputVelocity = false;

	const bool bHasPreviousLocalToWorld = GetExtension<FVelocitySceneExtension>().GetComponentPreviousLocalToWorld(PrimitiveSceneInfo->PrimitiveComponentId, PreviousLocalToWorld);
	if (bHasPreviousLocalToWorld)
	{
		bOutputVelocity = !LocalToWorld.Equals(PreviousLocalToWorld, 0.0001f);
	}

	bHasPrecomputedVolumetricLightmap = FVolumetricLightmapSceneExtension::HasVolumetricLightmap(this);

	SingleCaptureIndex = GetExtension<FReflectionEnvironmentSceneExtension>().GetSingleCaptureIndex(PrimitiveSceneInfo->GetSceneDataId());
}

void FScene::BuildPrimitiveUniformShaderParameters_RenderThread(const FPrimitiveSceneInfo* PrimitiveSceneInfo, FPrimitiveUniformShaderParametersBuilder& Builder) const
{
	const FPrimitiveSceneProxy* Proxy = PrimitiveSceneInfo->Proxy;

	const FMatrix LocalToWorld = Proxy->GetLocalToWorld();

	bool bOutputVelocity = Proxy->AlwaysHasVelocity() || (Proxy->IsNaniteMesh() && Proxy->IsSkinnedMesh());
	const bool bHasPrecomputedVolumetricLightmap = FVolumetricLightmapSceneExtension::HasVolumetricLightmap(this);

	const int32 SingleCaptureIndex = GetExtension<FReflectionEnvironmentSceneExtension>().GetSingleCaptureIndex(PrimitiveSceneInfo->GetSceneDataId());

	Builder.LocalToWorld(LocalToWorld)
			.SingleCaptureIndex(SingleCaptureIndex)
			.UseVolumetricLightmap(bHasPrecomputedVolumetricLightmap);

	// Only set up previous transform if we actually have one.
	if (const FMatrix* RESTRICT PreviousLocalToWorld = GetExtension<FVelocitySceneExtension>().GetComponentPreviousLocalToWorld(PrimitiveSceneInfo->PrimitiveComponentId))
	{
		Builder.PreviousLocalToWorld(*PreviousLocalToWorld);
		bOutputVelocity = bOutputVelocity || !LocalToWorld.Equals(*PreviousLocalToWorld, 0.0001f);
	}
	Builder.OutputVelocity(bOutputVelocity)
			.LightmapDataIndex(PrimitiveSceneInfo->GetLightmapDataOffset());

	SceneData::FPrimitiveId ScenePrimitiveId = PrimitiveSceneInfo->GetSceneDataId();
	// TODO: move all scene data here, basically. Maybe remove ensure if there are some valid cases where we hit this that make sense...
	if (ensureAlways(ScenePrimitiveId.IsValid()))
	{
		const FInstanceDataAllocation& InstanceDataAllocation = PrimitiveData.InstanceDataAllocations[ScenePrimitiveId];
		Builder.InstanceSceneDataOffset(InstanceDataAllocation.InstanceSceneDataOffset)
				.NumInstanceSceneDataEntries(InstanceDataAllocation.NumInstanceSceneDataEntries)
				.InstancePayloadDataOffset(InstanceDataAllocation.InstancePayloadDataOffset)
				.InstancePayloadDataStride(InstanceDataAllocation.InstancePayloadDataStride)
				.InstancePayloadExtensionSize(InstanceDataAllocation.InstancePayloadExtensionSize)
				.PersistentPrimitiveIndex(ScenePrimitiveId.Index);
	}
}

bool DoesPlatformNeedLocalLightPrimitiveInteraction(EShaderPlatform ShaderPlatform)
{
	// Required on mobile: forward opaque picks its local light permutation from the interactions, spot and point light shadows gather casters from them
	if (IsMobilePlatform(ShaderPlatform))
	{
		return MobileRequiresStaticMeshUpdateOnLocalLightChange(ShaderPlatform) || IsMobileMovableSpotlightShadowsEnabled(ShaderPlatform) || FReadOnlyCVARCache::EnablePointLightShadows(ShaderPlatform);
	}

	const int32 Mode = CVarVisibilityLocalLightPrimitiveInteraction.GetValueOnRenderThread();
	return Mode != 0 && !(Mode == 2 && (MegaLights::IsEnabledInProject(ShaderPlatform) || LumenPT::IsEnabledInProject(ShaderPlatform)));
}

void FScene::UpdateLightTransform_RenderThread(SceneData::FLightId SceneLightId, FLightSceneInfo* LightSceneInfo, const FMatrix& LightToWorld, const FVector4& Position)
{
	SCOPED_NAMED_EVENT(FScene_UpdateLightTransform_RenderThread, FColor::Yellow);

	// This is called without a valid ID when the update is fused with an 'add' command (saves redundant scene updates to do the update first)
	const bool bHasId = SceneLightId.IsValid();

	// Invalidate the path tracer if the transform actually changed
	// NOTE: Position is derived from the Matrix, so there is no need to check it separately
	const bool bTransformChanged = !LightToWorld.Equals(LightSceneInfo->Proxy->LightToWorld, SMALL_NUMBER);
	if (bTransformChanged)
	{
		InvalidatePathTracedOutput();
	}

	// Update the light's transform and position.
	LightSceneInfo->Proxy->SetTransform(LightToWorld, Position);

	// Also update the LightSceneInfoCompact (if one exists)
	if (bHasId)
	{
		checkSlow(LightSceneData.LightSceneInfoCompact[SceneLightId].LightSceneInfo == LightSceneInfo);

		// TODO: This updates the BoundingSphere in the light scene info compact, but also a bunch of other properties.
		LightSceneData.LightSceneInfoCompact.GetWriteReference(SceneLightId).Init(LightSceneInfo);
		LightSceneData.TransformDirty.MarkDirty(SceneLightId);

		// Local light pairs depend on the transform and the radius, which can change with the same transform.
		if (LightSceneData.LightSceneInfoCompact[SceneLightId].LightType != LightType_Directional)
		{
			GetExtension<UE::Shadow::FLightPrimitivePairSceneExtension>().UpdateLightTransform(*LightSceneInfo, bTransformChanged);
		}
	}
}

void FScene::RemoveLightSceneInfo_RenderThread(FLightSceneInfo* LightSceneInfo)
{
	SCOPE_CYCLE_COUNTER(STAT_RemoveSceneLightTime);

	check(LightSceneInfo->bVisible);

	const bool bDirectionalLight = LightSceneInfo->Proxy->GetLightType() == LightType_Directional;

	if (bDirectionalLight)
	{
		DirectionalLights.Remove(LightSceneInfo);
	}

	if (GetExtension<FDirectionalLightSceneExtension>().RemoveLight(LightSceneInfo))
	{
		bScenesPrimitivesNeedStaticMeshElementUpdate = true;
	}

	GetExtension<FSkyAtmosphereSceneExtension>().ProcessAtmosphereLightRemoval_RenderThread(LightSceneInfo);

	// Remove the light from the scene.
	LightSceneInfo->RemoveFromScene();

	if (!LightSceneInfo->Proxy->HasStaticShadowing()
		&& LightSceneInfo->Proxy->CastsDynamicShadow()
		&& LightSceneInfo->GetDynamicShadowMapChannel() == -1)
	{
		OverflowingDynamicShadowedLights.Remove(LightSceneInfo->Proxy->GetOwnerNameOrLabel());
	}

	InvalidatePathTracedOutput();

	if (LightSceneInfo->Proxy->GetLightType() == LightType_Rect)
	{
		const FRectLightSceneProxy* RectProxy = (const FRectLightSceneProxy*)LightSceneInfo->Proxy;
		RectLightAtlas::RemoveTexture(RectProxy->RectAtlasId);
	}

	if (LightSceneInfo->Proxy->GetIESTextureHandle().IsValid())
	{
		IESAtlas::RemoveTexture(LightSceneInfo->Proxy->IESAtlasId);
	}

	// Free the light scene info and proxy.
	delete LightSceneInfo->Proxy;
	delete LightSceneInfo;
}

ILegacySceneProxyFactory* FScene::GetLegacySceneProxyFactory()
{
	return LegacySceneProxyFactory.Get();
}

void FScene::AddWindSource(UWindDirectionalSourceComponent* WindComponent)
{
	GetExtension<FWindSceneExtension>().AddWindSource(WindComponent);
}

void FScene::RemoveWindSource(UWindDirectionalSourceComponent* WindComponent)
{
	GetExtension<FWindSceneExtension>().RemoveWindSource(WindComponent);
}

void FScene::UpdateWindSource(UWindDirectionalSourceComponent* WindComponent)
{
	GetExtension<FWindSceneExtension>().UpdateWindSource(WindComponent);
}

void FScene::GetWindParameters_GameThread(const FVector& Position, FVector& OutDirection, float& OutSpeed, float& OutMinGustAmt, float& OutMaxGustAmt) const
{
	GetExtension<FWindSceneExtension>().GetWindParameters_GameThread(Position, OutDirection, OutSpeed, OutMinGustAmt, OutMaxGustAmt);
}

void FScene::AddSpeedTreeWind(FVertexFactory* VertexFactory, const UStaticMesh* StaticMesh)
{
	GetExtension<FWindSceneExtension>().AddSpeedTreeWind(VertexFactory, StaticMesh);
}

void FScene::RemoveSpeedTreeWind_RenderThread(class FVertexFactory* VertexFactory, const class UStaticMesh* StaticMesh)
{
	GetExtension<FWindSceneExtension>().RemoveSpeedTreeWind_RenderThread(VertexFactory, StaticMesh);
}

void FScene::UpdateSpeedTreeWind(double CurrentTime)
{
	GetExtension<FWindSceneExtension>().UpdateSpeedTreeWind(CurrentTime);
}

FRHIUniformBuffer* FScene::GetSpeedTreeUniformBuffer(const FVertexFactory* VertexFactory) const
{
	return GetExtension<FWindSceneExtension>().GetSpeedTreeUniformBuffer(VertexFactory);
}

/**
 * Retrieves the lights interacting with the passed in primitive and adds them to the out array.
 *
 * Render thread version of function.
 * 
 * @param	Primitive				Primitive to retrieve interacting lights for
 * @param	RelevantLights	[out]	Array of lights interacting with primitive
 */
void FScene::GetRelevantLights_RenderThread( const FPrimitiveSceneProxy* PrimitiveSceneProxy, TArray<const FLightSceneProxy*> &OutRelevantLights ) const
{
	GetExtension<UE::Shadow::FLightPrimitivePairSceneExtension>().ForEachInteractingLight(*PrimitiveSceneProxy->GetPrimitiveSceneInfo(), [&OutRelevantLights](const FLightSceneInfo& Light)
	{
		OutRelevantLights.Add(Light.Proxy);
	});
}

/**
 * Retrieves the lights interacting with the passed in primitive and adds them to the out array.
 *
 * @param	Primitive				Primitive to retrieve interacting lights for
 * @param	RelevantLights	[out]	Array of lights interacting with primitive
 */
void FScene::GetRelevantLights( UPrimitiveComponent* Primitive, TArray<const ULightComponent*>* RelevantLights ) const
{
	if( Primitive && RelevantLights && Primitive->GetSceneProxy() != nullptr)
	{
		TSet<FLightComponentId> RelevantLightIds;
		ENQUEUE_RENDER_COMMAND(FGetRelevantLightsCommand)(
			[this, PrimitiveSceneProxy = Primitive->GetSceneProxy(), &RelevantLightIds] (FRHICommandListBase&)
			{
				TArray<const FLightSceneProxy*> RelevantLightProxies;
				GetRelevantLights_RenderThread( PrimitiveSceneProxy, RelevantLightProxies );
				for (const FLightSceneProxy* LightSceneProxy : RelevantLightProxies)
				{
					check(LightSceneProxy);
					RelevantLightIds.Add(LightSceneProxy->GetLightComponentId());
				}
			});

		// We need to block the main thread as the rendering thread needs to finish modifying the set before we can continue.
		FlushRenderingCommands();

		for (TObjectIterator<ULightComponent> LightComponentIt; LightComponentIt; ++LightComponentIt)
		{
			if (RelevantLightIds.Contains(LightComponentIt->GetLightComponentId()))
			{
				RelevantLights->Add(*LightComponentIt);
			}
		}
	}
}

int32 FScene::GetRelevantLightCount(UPrimitiveComponent* Primitive) const
{
	int32 Count = 0;
	if (Primitive && Primitive->GetSceneProxy() != nullptr)
	{
		// Add interacting lights to the array.
		ENQUEUE_RENDER_COMMAND(FGetRelevantLightsCommand)(
			[this, PrimitiveSceneProxy = Primitive->GetSceneProxy(), &Count](FRHICommandListBase&)
			{
				TArray<const FLightSceneProxy*> RelevantLightProxies;
				GetRelevantLights_RenderThread(PrimitiveSceneProxy, RelevantLightProxies);
				for (const FLightSceneProxy* LightSceneProxy : RelevantLightProxies)
				{
					if (LightSceneProxy->GetLightComponentId().IsValid())
					{
						++Count;
					}
				}
			});
	}

	// Flush rendering commands to wait for command to execute
	FlushRenderingCommands();

	return Count;
}

/** Sets the precomputed visibility handler for the scene, or NULL to clear the current one. */
void FScene::SetPrecomputedVisibility(const FPrecomputedVisibilityHandler* NewPrecomputedVisibilityHandler)
{
	FScene* Scene = this;
	ENQUEUE_RENDER_COMMAND(UpdatePrecomputedVisibility)(
		[Scene, NewPrecomputedVisibilityHandler] (FRHICommandListBase&)
		{
			Scene->PrecomputedVisibilityHandler = NewPrecomputedVisibilityHandler;
		});
}

void FScene::UpdateCachedRenderStates(FPrimitiveSceneProxy* SceneProxy)
{
	if (SceneProxy->GetPrimitiveSceneInfo())
	{
		SceneProxy->GetPrimitiveSceneInfo()->RequestStaticMeshUpdate();
	}
}

CSV_DECLARE_CATEGORY_MODULE_EXTERN(RENDERASSETS_API, MaterialInstance);

void FScene::AddMaterialFallbackProxyDependency(const UMaterialInstance* MaterialInstance, FPrimitiveSceneInfo* Primitive)
{
	FScopeLock Lock(&MaterialFallbackDependents.Lock);

	// A destroyed instance never materializes, so an entry inserted after its BeginDestroy purge would never be consumed.
	if (MaterialInstance->HasAnyFlags(RF_BeginDestroyed))
	{
		return;
	}

	// A non-null re-read means the flush may already have run, so queue the rebuild directly. Never block here: a game-thread transaction holds
	// instance mutexes until commit and its commit handlers take this lock, so a contended instance is treated as materialized instead.
	FMaterialInstanceRenderProxy* InstanceRenderProxy = nullptr;
	if (!MaterialInstance->TryGetInstanceRenderProxy(InstanceRenderProxy) || InstanceRenderProxy)
	{
		RequestStaticMeshRebuild(Primitive->GetSceneDataId());
		return;
	}

	// Set semantics: a primitive with several sections on the same instance registers once per section bake.
	MaterialFallbackDependents.DependentsByInstance.FindOrAdd(MaterialInstance).Add(Primitive->GetSceneDataId());
}

#if RHI_RAYTRACING

FRayTracingDynamicGeometryUpdateManager* FScene::GetRayTracingDynamicGeometryUpdateManager()
{
	FRayTracingSceneExtension* Extension = GetExtensionPtr<FRayTracingSceneExtension>();
	return Extension ? Extension->GetDynamicGeometryUpdateManager() : nullptr;
}

void FScene::UpdateCachedRayTracingState(FPrimitiveSceneProxy* SceneProxy)
{
	check(IsInRenderingThread());

	if (FPrimitiveSceneInfo* PrimitiveSceneInfo = SceneProxy->GetPrimitiveSceneInfo())
	{
		if (PrimitiveSceneInfo->IsIndexValid())
		{
			FRayTracingSceneExtension* RayTracingSceneExtension = GetExtensionPtr<FRayTracingSceneExtension>();
			if (RayTracingSceneExtension != nullptr)
			{
				RayTracingSceneExtension->CachedRayTracingData.MarkDirty(PrimitiveSceneInfo->GetSceneDataId());
			}
		}
	}
}

#endif // RHI_RAYTRACING

void FScene::EndFrame(FRHICommandListImmediate& RHICmdList, const FGameTime& Time)
{
	// Performs a final update of any queued scene primitives in the case where the scene wasn't rendered to avoid a build-up of queued data that is never flushed.
	if (LastTimedUpdateFrameCounter != GFrameCounterRenderThread)
	{
		UpdateAllPrimitiveSceneInfos(RHICmdList, &Time);
	}

#if RHI_RAYTRACING
	RayTracingScene.EndFrame();

	if (FRayTracingSceneExtension* RayTracingSceneExtension = GetExtensionPtr<FRayTracingSceneExtension>())
	{
		RayTracingSceneExtension->EndFrame();
	}
#endif
}

/**
 * @return		true if hit proxies should be rendered in this scene.
 */
bool FScene::RequiresHitProxies() const
{
	return (GIsEditor && bRequiresHitProxies);
}

void FScene::Release()
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FScene::Release);

#if !(UE_BUILD_SHIPPING || UE_BUILD_TEST)
	// Verify that no components reference this scene being destroyed
	static bool bTriggeredOnce = false;

	// The assert loop is only valid on final teardown.
	bool bSkipValidation = false;
#if WITH_RUNTIME_FEATURE_LEVEL_SWITCH
	bSkipValidation = GRuntimeFeatureLevelSwitchInPlaceRecreate;
#endif
	if (!bTriggeredOnce && !bSkipValidation)
	{
		for (auto* ActorComponent : TObjectRange<UActorComponent>())
		{
#if WITH_EDITOR
			// While a scene is being replaced, some components stay registered with nothing in the scene. That is expected, so do not flag them.
			const bool bFollowsSceneRecreate = FGlobalComponentReregisterContext::IsWaitingForSceneRecreate(ActorComponent);
#else
			const bool bFollowsSceneRecreate = false;
#endif
			if ( !ensureMsgf(!ActorComponent->IsRegistered() || bFollowsSceneRecreate || ActorComponent->GetScene() != this,
					TEXT("Component Name: %s World Name: %s Component Asset: %s"),
										*ActorComponent->GetFullName(),
										*FullWorldName,
										*ActorComponent->AdditionalStatObject()->GetPathName()) )
			{
				bTriggeredOnce = true;
				break;
			}
		}
	}
#endif

	// A scene the module tracks leaves it here, once; a directly constructed scene, or one that outlived the module, has no owner to tell.
	if (OwningModule)
	{
		FRendererModule* Module = OwningModule;
		OwningModule = nullptr;
		Module->RemoveScene(this);
	}

	UE::RenderCommandPipe::FSyncScope SyncScope;

	FScene* Scene = this;
	
	if (SkeletalMeshUpdater)
	{
		SkeletalMeshUpdater->Shutdown();
	}

	// The release's scene update is the last this scene consumes: it has to see the deletions of the lights released this frame
	// (scene recreate), still in the open tick, or nothing would free their scene infos and proxies.
	if (UStateStreamSubsystem* StateStreamSubsystem = GetWorld() ? GetWorld()->GetSubsystem<UStateStreamSubsystem>() : nullptr)
	{
		StateStreamSubsystem->SubmitProducerTicks();
	}

	// Send a command to the rendering thread to release the scene.
	ENQUEUE_SCENE_UPDATE(FReleaseCommand, Scene)(
		[Scene
		](FRHICommandListImmediate& RHICmdList)
		{
			// Flush any remaining batched primitive update commands before deleting the scene.
			FUpdateParameters UpdateParameters;
			UpdateParameters.bDestruction = true;

			// Scope required so that the GraphBuilder is destructed before this Scene
			{
				FRDGBuilder GraphBuilder(RHICmdList, FRDGEventName(TEXT("UpdateAllPrimitiveSceneInfos")));
				// Declared after the builder so its wait for the update's tasks runs before the builder's allocations go away.
				FRendererSceneDataScope SceneDataSyncScope(GraphBuilder, Scene->GetShaderPlatform());
				Scene->Update(GraphBuilder, UpdateParameters);
				SceneDataSyncScope.End();
				GraphBuilder.Execute();
			}

			// Wait for RDG to complete async deletion as scene extensions can be allocated through RDG.
			FRDGBuilder::WaitForAsyncDeleteTask();

			delete Scene;
		});
}

bool FScene::HaveMeshPassSettingsChanged() const
{
	check(IsInGameThread());
	return FMeshPassSettings::Compute(GetShaderPlatform(), GetFeatureLevel()) != MeshPassSettings_GameThread;
}

void FScene::ApplyMeshPassSettings()
{
	check(IsInGameThread());

	const FMeshPassSettings NewMeshPassSettings = FMeshPassSettings::Compute(GetShaderPlatform(), GetFeatureLevel());
	MeshPassSettings_GameThread = NewMeshPassSettings;

	ENQUEUE_RENDER_COMMAND(ApplyMeshPassSettings)(
		[this, NewMeshPassSettings](FRHICommandListBase&)
	{
		MeshPassSettings = NewMeshPassSettings;
	});
}

void FScene::UpdateEarlyZPassMode()
{
	if (HaveMeshPassSettingsChanged())
	{
		FGlobalComponentRecreateRenderStateContext RecreateRenderState;
		ApplyMeshPassSettings();
	}
}

FMeshPassSettings FMeshPassSettings::Compute(EShaderPlatform ShaderPlatform, ERHIFeatureLevel::Type FeatureLevel)
{
	FMeshPassSettings Settings;
	FScene::ComputeEarlyZPassMode(FeatureLevel, Settings.EarlyZPassMode, Settings.bEarlyZPassMovable);
	Settings.DefaultBasePassDepthStencilAccess = FScene::ComputeDefaultBasePassDepthStencilAccess(FeatureLevel);
	Settings.bCacheVelocityForMobileAA = FVelocityRendering::ShouldCacheVelocityForMobileAA(ShaderPlatform, FeatureLevel);
	Settings.NumMSAASamples = GetDefaultMSAACount(FeatureLevel, GDynamicRHI->RHIGetPlatformTextureMaxSampleCount());
	return Settings;
}

FMeshPassSettings FScene::GetOrComputeMeshPassSettings(const FScene* Scene, ERHIFeatureLevel::Type InFeatureLevel)
{
	return Scene ? Scene->GetMeshPassSettings() : FMeshPassSettings::Compute(GetFeatureLevelShaderPlatform(InFeatureLevel), InFeatureLevel);
}

// Cached mesh draw commands and the PSOs precached for them bake in the mesh pass settings, so a change recreates every render
// state. The scenes take their new settings inside the recreate, before the primitives are added back.
static void UpdateMeshPassSettingsCVarSinkFunction()
{
	// Sinks also run when config sets console variables, which can come before anything has started this module. There are
	// no scenes to update then, and starting the module from here would start it in a process that may never render.
	IRendererModule* RendererModule = FModuleManager::GetModulePtr<IRendererModule>("Renderer");
	if (!RendererModule)
	{
		return;
	}

	TOptional<FGlobalComponentRecreateRenderStateContext> RecreateRenderState;
	for (FSceneInterface* SceneInterface : RendererModule->GetAllocatedScenes())
	{
		FScene* Scene = SceneInterface->GetRenderScene();
		if (Scene && Scene->HaveMeshPassSettingsChanged())
		{
			if (!RecreateRenderState.IsSet())
			{
				UE_LOGF(LogRenderer, Log, "Recreating render states: mesh pass settings change");
				RecreateRenderState.Emplace();
			}
			Scene->ApplyMeshPassSettings();
		}
	}
}

static FAutoConsoleVariableSink CVarUpdateMeshPassSettingsSink(FConsoleCommandDelegate::CreateStatic(&UpdateMeshPassSettingsCVarSinkFunction));

FExclusiveDepthStencil::Type FScene::ComputeDefaultBasePassDepthStencilAccess(ERHIFeatureLevel::Type InFeatureLevel)
{
	FExclusiveDepthStencil::Type BasePassDepthStencilAccess = FExclusiveDepthStencil::DepthWrite_StencilWrite;

	const EShaderPlatform ShaderPlatform = GetFeatureLevelShaderPlatform(InFeatureLevel);
	if (GetFeatureLevelShadingPath(InFeatureLevel) == EShadingPath::Mobile)
	{
		if (MobileUsesFullDepthPrepass(ShaderPlatform))
		{
			BasePassDepthStencilAccess = FExclusiveDepthStencil::DepthRead_StencilWrite;
		}
	}
	else
	{
		if (ShouldForceFullDepthPass(ShaderPlatform)
			&& CVarBasePassWriteDepthEvenWithFullPrepass.GetValueOnAnyThread() == 0)
		{
			BasePassDepthStencilAccess = FExclusiveDepthStencil::DepthRead_StencilWrite;
		}
	}

	return BasePassDepthStencilAccess;
}

void FScene::ComputeEarlyZPassMode(ERHIFeatureLevel::Type InFeatureLevel, EDepthDrawingMode & OutZPassMode, bool& bOutEarlyZPassMovable)
{
	OutZPassMode = DDM_NonMaskedOnly;
	bOutEarlyZPassMovable = false;

	const EShaderPlatform ShaderPlatform = GetFeatureLevelShaderPlatform(InFeatureLevel);
	if (GetFeatureLevelShadingPath(InFeatureLevel) == EShadingPath::Deferred)
	{
		// developer override, good for profiling, can be useful as project setting
		{
			const int32 CVarValue = CVarEarlyZPass.GetValueOnAnyThread();

				switch (CVarValue)
				{
				case 0: OutZPassMode = DDM_None; break;
				case 1: OutZPassMode = DDM_NonMaskedOnly; break;
				case 2: OutZPassMode = DDM_AllOccluders; break;
				case 3: break;	// Note: 3 indicates "default behavior" and does not specify an override
				}
		}

		if (ShouldForceFullDepthPass(ShaderPlatform))
		{
			// DBuffer decals and stencil LOD dithering force a full prepass
			const bool bDepthPassCanOutputVelocity = FVelocityRendering::DepthPassCanOutputVelocity(InFeatureLevel);
			OutZPassMode = bDepthPassCanOutputVelocity ? DDM_AllOpaqueNoVelocity : DDM_AllOpaque;
			bOutEarlyZPassMovable = bDepthPassCanOutputVelocity ? false : true;
		}
	}
	else if (GetFeatureLevelShadingPath(InFeatureLevel) == EShadingPath::Mobile)
	{
		OutZPassMode = DDM_None;
				 
		const bool bMaskedOnlyPrePass = FReadOnlyCVARCache::MobileEarlyZPass(ShaderPlatform) == 2;
		if (bMaskedOnlyPrePass)
		{
			OutZPassMode = DDM_MaskedOnly;
		}

		if (MobileUsesFullDepthPrepass(ShaderPlatform))
		{
			const bool bDepthPassCanOutputVelocity = PlatformSupportsVelocityRendering(ShaderPlatform) && FVelocityRendering::DepthPassCanOutputVelocity(InFeatureLevel);
			OutZPassMode = bDepthPassCanOutputVelocity ? DDM_AllOpaqueNoVelocity : DDM_AllOpaque;
		}
	}
}

void FScene::DumpUnbuiltLightInteractions( FOutputDevice& Ar ) const
{
	TSet<FString> LightsWithUnbuiltInteractions;
	TSet<FString> PrimitivesWithUnbuiltInteractions;

	// The pairs are evaluated on the render thread (proxy relevance), the component names on the game thread.
	TSet<const UPrimitiveComponent*> PrimitiveComponentsWithUnbuiltInteractions;
	ENQUEUE_RENDER_COMMAND(DumpUnbuiltLightInteractions)([this, &LightsWithUnbuiltInteractions, &PrimitiveComponentsWithUnbuiltInteractions](FRHICommandListImmediate&)
	{
		const UE::Shadow::FLightPrimitivePairSceneExtension& LightPrimitivePairs = GetExtension<UE::Shadow::FLightPrimitivePairSceneExtension>();
		for (const FLightSceneInfoCompact& LightCompactInfo : LightSceneData.LightSceneInfoCompact.GetReadView())
		{
			FLightSceneInfo* LightSceneInfo = LightCompactInfo.LightSceneInfo;
			if (!LightPrimitivePairs.HasLight(LightSceneInfo->Id))
			{
				continue;
			}

			bool bLightHasUnbuiltInteractions = false;
			for (const UE::Shadow::FLightPrimitivePair& Pair : LightPrimitivePairs.GetPairs(LightSceneInfo->Id, UE::Shadow::EPairSet::All))
			{
				if (EnumHasAnyFlags(Pair.Decision.Status, UE::Shadow::EPairStatus::UnbuiltShadow))
				{
					bLightHasUnbuiltInteractions = true;
					PrimitiveComponentsWithUnbuiltInteractions.Add(GetPrimitiveSceneInfo(Pair.Primitive)->GetComponentForDebugOnly());
				}
			}

			if (bLightHasUnbuiltInteractions)
			{
				LightsWithUnbuiltInteractions.Add(LightSceneInfo->Proxy->GetOwnerNameOrLabel());
			}
		}
	});

	FlushRenderingCommands();

	for (const UPrimitiveComponent* Component : PrimitiveComponentsWithUnbuiltInteractions)
	{
		PrimitivesWithUnbuiltInteractions.Add(Component->GetFullName());
	}

	Ar.Logf( TEXT( "DumpUnbuiltLightIteractions" ) );
	Ar.Logf( TEXT( "Lights with unbuilt interactions: %d" ), LightsWithUnbuiltInteractions.Num() );
	for (auto &LightName : LightsWithUnbuiltInteractions)
	{
		Ar.Logf(TEXT("    Light %s"), *LightName);
	}

	Ar.Logf( TEXT( "" ) );
	Ar.Logf( TEXT( "Primitives with unbuilt interactions: %d" ), PrimitivesWithUnbuiltInteractions.Num() );
	for (auto &PrimitiveName : PrimitivesWithUnbuiltInteractions)
	{
		Ar.Logf(TEXT("    Primitive %s"), *PrimitiveName);
	}
}

/**
 * Exports the scene.
 *
 * @param	Ar		The Archive used for exporting.
 **/
void FScene::Export( FArchive& Ar ) const
{
	
}

void FScene::ApplyWorldOffset(const FVector& InOffset)
{
	{
		UE::RenderCommandPipe::FSyncScope SyncScope;

		// Send a command to the rendering thread to shift scene data
		FScene* Scene = this;
		FVector Offset = InOffset;
		ENQUEUE_SCENE_UPDATE(FApplyWorldOffset, Scene)(
			[Scene, Offset](FRHICommandListImmediate& RHICmdList)
			{
				Scene->UpdateAllPrimitiveSceneInfos(RHICmdList);
				Scene->ApplyWorldOffset_RenderThread(RHICmdList, Offset);
			});
	}

	// The update consumes the newest state stream tick when it runs, then shifts. Run it before the game thread closes another
	// tick: the components shifted right after this call publish shifted transforms, which would otherwise be shifted twice.
	FlushRenderingCommands();
}

void FScene::ApplyWorldOffset_RenderThread(FRHICommandListBase& RHICmdList, const FVector& InOffset)
{
	QUICK_SCOPE_CYCLE_COUNTER(STAT_SceneApplyWorldOffset);
	
	GPUScene.bUpdateAllPrimitives = true;

	// Primitives
	for (FPrimitiveSceneProxy* Proxy : PrimitiveData.PrimitiveSceneProxies.GetReadView())
	{
		// TODO: Refactor ApplyWorldOffset + SetTransform such that it doesn't do all the redundant work it currently does.
		Proxy->ApplyWorldOffset(RHICmdList, InOffset);
	}

	// Primitive transforms
	{
		auto TransformsRW = PrimitiveData.Transforms.GetWriteView();
		for (FMatrix& PrimitiveTransform : TransformsRW)
		{
			PrimitiveTransform.SetOrigin(PrimitiveTransform.GetOrigin() + InOffset);
	}
	}

	// Primitive bounds
	{
		auto BoundsRW = PrimitiveData.PrimitiveBounds.GetWriteView();
		for (FPrimitiveBounds& Bounds : BoundsRW)
		{
			Bounds.BoxSphereBounds.Origin += InOffset;
	}
	}

#if RHI_RAYTRACING
	if (FRayTracingSceneExtension* RayTracingSceneExtension = GetExtensionPtr<FRayTracingSceneExtension>())
	{
		RayTracingSceneExtension->ApplyWorldOffset(InOffset);
	}
#endif

	// Primitive occlusion bounds
	{
		auto CustomOcclusionBoundsRW = PrimitiveData.CustomOcclusionBounds.GetWriteView();
		for (FBoxSphereBounds& CustomOcclusionBounds : CustomOcclusionBoundsRW)
		{
			CustomOcclusionBounds.Origin += InOffset;
		}
	}
	
	// Precomputed light volumes & indirect lighting cache invalidation
	if (FIndirectLightingSceneExtension* IndirectLightingExtension = GetExtensionPtr<FIndirectLightingSceneExtension>())
	{
		IndirectLightingExtension->ApplyWorldOffset(InOffset);
	}

	// Precomputed visibility
	if (PrecomputedVisibilityHandler)
	{
		const_cast<FPrecomputedVisibilityHandler*>(PrecomputedVisibilityHandler)->ApplyWorldOffset(InOffset);
	}
	
	// Primitives octree
	GetExtension<FPrimitiveOctreeExtension>().ApplyWorldOffset(InOffset);

	// Lights
	VectorRegister OffsetReg = VectorLoadFloat3_W0(&InOffset);

	for (auto& Light : LightSceneData.LightSceneInfoCompact.GetWriteView())
	{
		Light.BoundingSphereVector = VectorAdd(Light.BoundingSphereVector, OffsetReg);
		Light.LightSceneInfo->Proxy->ApplyWorldOffset(InOffset);
	}

	GetExtension<UE::Shadow::FLightPrimitivePairSceneExtension>().ApplyWorldOffset(InOffset);

	GetExtension<FShadowSceneExtension>().ApplyWorldOffset(InOffset);

	// Wind sources
	GetExtension<FWindSceneExtension>().ApplyWorldOffset(InOffset);

	// Reflection captures and planar reflections
	GetExtension<FReflectionEnvironmentSceneExtension>().ApplyWorldOffset(InOffset);

	// Exponential Fog
	GetExtension<FHeightFogSceneExtension>().ApplyWorldOffset(InOffset);

	// SkyAtmospheres
	GetExtension<FSkyAtmosphereSceneExtension>().ApplyWorldOffset(InOffset);
	
	
	GetExtension<FVelocitySceneExtension>().ApplyOffset(InOffset);
}

void FScene::OnLevelAddedToWorld(const FName& InLevelAddedName, UWorld* InWorld, bool bIsLightingScenario)
{
	if (bIsLightingScenario)
	{
		InWorld->PropagateLightingScenarioChange();
	}

	FName LevelAddedName = InLevelAddedName;
	ENQUEUE_RENDER_COMMAND(FLevelAddedToWorld)(
		[this, LevelAddedName] (FRHICommandListBase&)
		{
			GetExtension<FLevelCommandSceneExtension>().AddLevelCommand(LevelAddedName, FLevelCommandSceneExtension::EOp::Add);
		});
}

void FScene::OnLevelRemovedFromWorld(const FName& InLevelRemovedName, UWorld* InWorld, bool bIsLightingScenario)
{
	if (bIsLightingScenario)
	{
		InWorld->PropagateLightingScenarioChange();
	}

	FName LevelRemovedName = InLevelRemovedName;
	ENQUEUE_RENDER_COMMAND(FLevelRemovedFromWorld)(
		[this, LevelRemovedName] (FRHICommandListBase&)
		{
			GetExtension<FLevelCommandSceneExtension>().AddLevelCommand(LevelRemovedName, FLevelCommandSceneExtension::EOp::Remove);
		});
}

void FScene::UpdatePrimitiveVelocityState_RenderThread(FPrimitiveSceneInfo* PrimitiveSceneInfo, bool bIsBeingMoved)
{
	GetExtension<FVelocitySceneExtension>().UpdatePrimitiveVelocityState(PrimitiveSceneInfo, bIsBeingMoved);
}

void FScene::UpdateAllPrimitiveSceneInfos(FRDGBuilder& GraphBuilder, EUpdateAllPrimitiveSceneInfosAsyncOps AsyncOps)
{
	FUpdateParameters Parameters;
	Parameters.AsyncOps = AsyncOps;
	Update(GraphBuilder, Parameters);
}

void FScene::UpdateAllPrimitiveSceneInfos(FRHICommandListImmediate& RHICmdList, const FGameTime* Time)
{
	FRDGBuilder GraphBuilder(RHICmdList, FRDGEventName(TEXT("UpdateAllPrimitiveSceneInfos")));
	// Declared after the builder so its wait for the update's tasks runs before the builder's allocations go away.
	FRendererSceneDataScope SceneDataSyncScope(GraphBuilder, GetShaderPlatform());
	FUpdateParameters Parameters;
	Parameters.Time = Time;
	Update(GraphBuilder, Parameters);
	SceneDataSyncScope.End();
	GraphBuilder.Execute();
}

FViewSceneChangeSet* FScene::ProcessViewChanges(FRDGBuilder& GraphBuilder, TConstArrayView<FViewInfo*> Views)
{
	FViewSceneChangeSet* ChangeSet = GraphBuilder.AllocObject<FViewSceneChangeSet>();
	ChangeSet->AddedViewIds.Reserve(Views.Num());
	ChangeSet->RemovedViewIds.Reserve(PersistentViewStateViewKeys.Num());

	uint64 NewViewStateDebugFlags = PersistentViewStateDebugFlags;

	// deferred cleanup of any view states that are no longer in the set of allocated IDs.
	for (auto It = PersistentViewStateViewKeys.CreateIterator(); It; ++It)
	{
		int32 ViewStateViewKey = (*It);
		if (!FSceneViewState_ActiveViewKeys.Contains(ViewStateViewKey))
		{
			ChangeSet->RemovedViewIds.Add(FPersistentViewId { It.GetIndex() });
			It.RemoveCurrent();

			NewViewStateDebugFlags &= ~(1ull << It.GetIndex());
		}
	}

	// helper to find existing persistent ID
	auto FindExistingPersistentId = [&](int32 InViewStateViewKey)
	{
		for (auto It = PersistentViewStateViewKeys.CreateConstIterator(); It; ++It)
		{
			int32 ViewStateViewKey = (*It);
			if (ViewStateViewKey == InViewStateViewKey)
			{
				return FPersistentViewId { It.GetIndex() };
			}
		}
		return FPersistentViewId{};
	};


	for (FViewInfo* View : Views)
	{
		FPersistentViewId PersistentViewId;
		if (View->ViewState != nullptr)
		{
			const int32 ViewKey = View->ViewState->GetViewKey();
			check(FSceneViewState_ActiveViewKeys.Contains(ViewKey));
			PersistentViewId = FindExistingPersistentId(ViewKey);

			if (!PersistentViewId.IsValid())
			{
				int32 StartIndex = 0;
				PersistentViewId = FPersistentViewId { PersistentViewStateViewKeys.EmplaceAtLowestFreeIndex(StartIndex, ViewKey) };
				ChangeSet->AddedViewIds.Emplace(PersistentViewId); 
			}
			
			if (View->RequiresDebugMaterials())
			{
				NewViewStateDebugFlags |= (1ull << PersistentViewId.Index);
			}
			else
			{
				NewViewStateDebugFlags &= ~(1ull << PersistentViewId.Index);
			}
		}
		// Note: In a future where view updates are decoupled from the rendering properly, this association should happen as part of the rendering. 
		View->PersistentViewId = PersistentViewId;
	}

	// Track changes in combined state of view debug flags.
	ChangeSet->bIsRequiresDebugMaterialChanged = NewViewStateDebugFlags != PersistentViewStateDebugFlags;
	PersistentViewStateDebugFlags = NewViewStateDebugFlags;

	// Extract scene time from the view family. Views should always be non-empty here;
	// ProcessViewChanges is only called when SceneUpdateInputs provides rendered views.
	if (ensureMsgf(Views.Num() > 0, TEXT("ProcessViewChanges called with no views")))
	{
		ChangeSet->CurrentTime = Views[0]->Family->Time;
	}

	ChangeSet->Views = Views;

	return ChangeSet;
}

void FScene::Update(FRDGBuilder& GraphBuilder, const FUpdateParameters& Parameters)
{
	LLM_SCOPE(ELLMTag::SceneRender);
	SCOPE_CYCLE_COUNTER(STAT_UpdateScenePrimitiveRenderThreadTime);

	check(IsInRenderingThread());
	check(!UE::RenderCommandPipe::IsReplaying());

	// Before any extension's PreSceneUpdate, so every consumer sees this frame's created/deleted entities.
	if (FStateStreamSceneExtension* StateStreamExtension = GetExtensionPtr<FStateStreamSceneExtension>())
	{
		const FRenderCommandTag* CommandTag = FRenderCommandTag::GetCurrent();
		ensureAlwaysMsgf(UE::StateStream::FSceneUpdateScope::IsActive() || !CVarStateStreamEnsureEnqueueSceneUpdate.GetValueOnRenderThread(),
			TEXT("Must use ENQUEUE_SCENE_UPDATE instead of ENQUEUE_RENDER_COMMAND when calling FScene::Update (suppress with r.StateStream.EnsureEnqueueSceneUpdate=0). ")
			TEXT("Offending command: %s, enqueued at \n%hs(%d)"),
			CommandTag ? CommandTag->GetName() : TEXT("unknown"),
			CommandTag && CommandTag->GetFile() ? CommandTag->GetFile() : "unknown",
			CommandTag ? CommandTag->GetLine() : 0);

		StateStreamExtension->InterpolateStateStreamData();
	}

	// Wait for all outstanding RHI command lists so we can safely modify proxies.
	GraphBuilder.RHICmdList.ImmediateFlush(EImmediateFlushType::WaitForOutstandingTasksOnly);

	ON_SCOPE_EXIT
	{
		// End the update stage: this discards all copy-on-write data and resets dirty tracking.
		LightSceneData.EndUpdate();
		PrimitiveData.EndUpdate();
	};

	FRendererModuleExtensions* RendererModuleExtensions = FRendererModuleExtensions::GetPtr();
	if (RendererModuleExtensions)
	{
		RendererModuleExtensions->PreSceneUpdate(*this, GraphBuilder);
	}

	const FSkeletalMeshUpdater::FSubmitData* SkeletalMeshSubmitData = &FSkeletalMeshUpdater::FSubmitData::EmptyData;

	// Only allow async compute when we are updating as part of a render and are allowing async ops to occur.
	const ERHIPipeline GPUSkinCachePipeline = GPUSkinCache && Parameters.AsyncOps != EUpdateAllPrimitiveSceneInfosAsyncOps::None ? FGPUSkinCache::GetDispatchPipeline(GraphBuilder) : ERHIPipeline::Graphics;

	if (SkeletalMeshUpdater)
	{
		SkeletalMeshSubmitData = &SkeletalMeshUpdater->Submit(GraphBuilder, GPUSkinCachePipeline);
		GPUSkinUpdateTask = SkeletalMeshSubmitData->GetSkinCacheTask();
	}

	// Check if the skin cache is available here, because we might be midway through a feature level change
	if (GPUSkinCache && IsGPUSkinCacheAvailable(GetFeatureLevelShaderPlatform(GetFeatureLevel())))
	{
		GPUSkinCacheTask = GPUSkinCache->Dispatch(GraphBuilder, SkeletalMeshSubmitData->GetSkinCacheTask(), GPUSkinCachePipeline);
	}

	UpdateUniformExpressionsTask = {};
	FMaterialRenderProxy::UpdateDeferredCachedUniformExpressions(GraphBuilder.RHICmdList, EnumHasAnyFlags(Parameters.AsyncOps, EUpdateAllPrimitiveSceneInfosAsyncOps::CacheMaterialUniformExpressions) ? &UpdateUniformExpressionsTask : nullptr);

	RDG_EVENT_SCOPE(GraphBuilder, "UpdateAllPrimitiveSceneInfos");

	// Allocated with render graph lifetime, safe to reference from RDG tasks.
	FSceneUpdateChangeSetStorage& SceneUpdateChangeSetStorage = *GraphBuilder.AllocObject<FSceneUpdateChangeSetStorage>(Parameters.ViewUpdateChangeSet);
	TArray<FPrimitiveSceneInfo*, SceneRenderingAllocator> DeletedPrimitiveSceneInfos;

	FSceneExtensionsUpdaters& SceneExtensionsUpdaters = *GraphBuilder.AllocObject<FSceneExtensionsUpdaters>(*this);

	// The light update runs inside the primitive pre-update window.
	PrimitiveData.BeginPreUpdate();

	// Every domain marks its deletions before the scene extensions' PreSceneUpdate, so it sees the whole scene in its pre-update state.
	FLightSceneExtension& LightExtension = GetExtension<FLightSceneExtension>();
	LightExtension.BeginUpdateSceneLights();

	FPrimitiveSceneExtension& PrimitiveExtension = GetExtension<FPrimitiveSceneExtension>();
	FPrimitiveSceneExtension::FPendingEntities PendingPrimitiveEntities;
	PrimitiveExtension.BeginUpdateScenePrimitives(GraphBuilder, SceneUpdateChangeSetStorage, DeletedPrimitiveSceneInfos, PendingPrimitiveEntities);

	FLevelCommandSceneExtension& LevelCommandExtension = GetExtension<FLevelCommandSceneExtension>();
	LevelCommandExtension.OnPreSceneUpdate();

	// TODO: Convert GPU-Scene to a scene extenion
	GPUScene.OnPreSceneUpdate(GraphBuilder);
	SceneExtensionsUpdaters.PreSceneUpdate(GraphBuilder, SceneUpdateChangeSetStorage.GetPreUpdateSet());

	{
		const FLightSceneChangeSet& LightChangeSet = LightExtension.UpdateSceneLights(GraphBuilder);
		// Before SkyAtmosphereOnRenderBegin, which prepares the atmosphere lights from the scene's atmosphere.
		GetExtension<FSkyAtmosphereSceneExtension>().UpdateSceneSkyAtmospheres();
		GetExtension<FVolumetricCloudSceneExtension>().UpdateSceneVolumetricClouds();
		// Before the reflection extension's PostSceneUpdate, which rebuilds the sorted captures from the registry.
		GetExtension<FReflectionEnvironmentSceneExtension>().UpdateSceneAmbientLightingVolumes(GraphBuilder.RHICmdList);

		// Give the renderer a chance to perform its last light proxy state updates that have to happen before the calls below, which launch async tasks reading light scene proxy data, GPU-Scene light data setup in particular.
		if (Parameters.Callbacks.SkyAtmosphereOnRenderBegin)
		{
			Parameters.Callbacks.SkyAtmosphereOnRenderBegin();
		}

		SceneExtensionsUpdaters.PostLightsUpdate(GraphBuilder, LightChangeSet);
		// Before GPU-Scene's light setup task, which reads atlas slots through the light proxies.
		if (RendererModuleExtensions)
		{
			RendererModuleExtensions->PostSceneLightsUpdate(*this, GraphBuilder);
		}
		GPUScene.OnPostLightSceneInfoUpdate(GraphBuilder, LightChangeSet);
	}

	GetExtension<FSkyLightSceneExtension>().UpdateSceneSkyLights();
	GetExtension<FLocalFogVolumeSceneExtension>().UpdateSceneLocalFogVolumes();
	GetExtension<FHeightFogSceneExtension>().UpdateSceneHeightFogs();

	// The removed primitives' ids freed, then the added ones allocated and bound to their entities.
	PrimitiveExtension.EndUpdateScenePrimitives(SceneUpdateChangeSetStorage, PendingPrimitiveEntities);

	// The primitive component walks below: each context carries the primitive's id in SceneDataId.
	UE::StateStream::FRenderStateStreamConsumer* RenderConsumer = UE::StateStream::GetRenderConsumer(this);
	using FPrimitiveContext = UE::StateStream::TRenderConsumerContext<UE::StateStream::Primitive::FEntity>;

	const TArray<FPrimitiveSceneInfo*, SceneRenderingAllocator> &AddedPrimitiveSceneInfos = SceneUpdateChangeSetStorage.AddedPrimitiveSceneInfos;

#if RHI_RAYTRACING
	FRayTracingSceneExtension* RayTracingSceneExtension = GetExtensionPtr<FRayTracingSceneExtension>();
#endif // RHI_RAYTRACING
	FRuntimeVirtualTextureSceneExtension* RuntimeVirtualTextureExtension = GetExtensionPtr<FRuntimeVirtualTextureSceneExtension>();
	FIndirectLightingSceneExtension* IndirectLightingExtension = GetExtensionPtr<FIndirectLightingSceneExtension>();

	const auto QueueFlushRuntimeVirtualTexture = [&](SceneData::FPrimitiveId ScenePrimitiveId)
	{
		if (RuntimeVirtualTextureExtension)
		{
			RuntimeVirtualTextureExtension->RequestFlush(ScenePrimitiveId);
		}
	};

	const auto QueueAddToScene = [&](SceneData::FPrimitiveId ScenePrimitiveId) -> bool
	{
		if (!PrimitiveData.PendingAddToScene.IsDirty(ScenePrimitiveId))
		{
			PrimitiveData.PendingAddToScene.MarkDirty(ScenePrimitiveId);
			return true;
		}
		return false;
	};

	const auto QueueAddStaticMeshes = [&](FPrimitiveSceneInfo* SceneInfo)
	{
		if (SceneInfo->bPendingDelete)
		{
			UE_LOGF(LogRenderer, Fatal, "SceneInfo %ls is marked for deletion but is being queued for static mesh updates. This is a race condition and will crash.", *SceneInfo->Proxy->GetOwnerName().ToString());
		}

		const SceneData::FPrimitiveId ScenePrimitiveId = SceneInfo->GetSceneDataId();
		if (!PrimitiveData.PendingAddStaticMeshes.IsDirty(ScenePrimitiveId))
		{
			PrimitiveData.PendingAddStaticMeshes.MarkDirty(ScenePrimitiveId);
			return true;
		}
		return false;
	};

	// The instance updates: the primitives whose instances the stream changed, then the GPUScene defrag relocations.
	TArray<FPrimitiveInstanceUpdate, SceneRenderingAllocator> UpdatedInstances;
	if (RenderConsumer)
	{
		RenderConsumer->ForeachDirtyComponents(
			[&UpdatedInstances](const UE::StateStream::Primitive::FInstanceBoundsComponent& ComponentData, const FPrimitiveContext& ConsumerContext)
		{
			UpdatedInstances.Add({ .ScenePrimitiveId = ConsumerContext.SceneDataId, .WorldBounds = ComponentData.WorldBounds, .LocalBounds = ComponentData.LocalBounds });
		});
	}
	GPUScene.SelectInstanceDefragRelocations(UpdatedInstances);

	// Perform instance releases before adds, such that allocator consolidation can happen only once.
	{
		CSV_SCOPED_TIMING_STAT_EXCLUSIVE(UpdatePrimitiveInstances);
		SCOPE_CYCLE_COUNTER(STAT_UpdatePrimitiveInstanceRenderThreadTime);
		auto InstanceDataAllocations = PrimitiveData.InstanceDataAllocations.GetReadView();
		auto InstanceDatas = PrimitiveData.InstanceData.GetReadView();
		auto PrimitiveSceneProxies = PrimitiveData.PrimitiveSceneProxies.GetReadView();
		for (const FPrimitiveInstanceUpdate& UpdateInstance : UpdatedInstances)
		{
			const SceneData::FPrimitiveId ScenePrimitiveId = UpdateInstance.ScenePrimitiveId;

			// No need to redundantly mark added primitives
			if (!PrimitiveData.DirtyState.IsAdded(ScenePrimitiveId))
			{
				FScopeCycleCounter Context(PrimitiveSceneProxies[ScenePrimitiveId]->GetStatId());

				const FInstanceDataAllocation InstanceDataAllocation = InstanceDataAllocations[ScenePrimitiveId];
				const FInstanceDataBufferHeader& InstanceDataBufferHeader = InstanceDatas[ScenePrimitiveId].GetHeader();

				// Append to queue if not added (if it is also added it will already be queued up)
				if (InstanceDataAllocation.NumInstanceSceneDataEntries != InstanceDataBufferHeader.NumInstances
					|| (InstanceDataBufferHeader.NumInstances > 0 && InstanceDataAllocation.InstancePayloadDataStride != InstanceDataBufferHeader.PayloadDataStride)
					|| (InstanceDataBufferHeader.NumInstances > 0 && InstanceDataAllocation.InstancePayloadExtensionSize != InstanceDataBufferHeader.NumPayloadExtensionFloat4s)
					// GPUScene defrag forces a realloc even when count/stride are unchanged, so the slots pack toward lower offsets.
					|| UpdateInstance.bForceReallocate)
				{
					// Note: we mark dirty and use that to drive FreeGPUSceneInstances - somewhat overloaderd meaning perhaps
					PrimitiveData.InstanceDataAllocations.MarkDirty(ScenePrimitiveId);
				}
			}
		}
	}

	GPUScene.FreeGPUSceneInstances();

	{
		CSV_SCOPED_TIMING_STAT_EXCLUSIVE(AddPrimitiveSceneInfos);
		SCOPE_CYCLE_COUNTER(STAT_AddScenePrimitiveRenderThreadTime);

		if (AddedPrimitiveSceneInfos.Num())
		{
			SCOPED_NAMED_EVENT(FScene_AddPrimitiveSceneInfos, FColor::Turquoise);

			auto SceneInfosRW = PrimitiveData.SceneInfos.GetWriteView();
			auto ProxiesRW = PrimitiveData.PrimitiveSceneProxies.GetWriteView();
			auto TransformsRW = PrimitiveData.Transforms.GetWriteView();
			auto PendingAddToSceneRW = PrimitiveData.PendingAddToScene.GetWriteView();

			for (FPrimitiveSceneInfo* PrimitiveSceneInfo : AddedPrimitiveSceneInfos)
			{
				FPrimitiveSceneProxy* SceneProxy = PrimitiveSceneInfo->Proxy;
				const SceneData::FPrimitiveId ScenePrimitiveId = PrimitiveSceneInfo->ScenePrimitiveId;
				check(ScenePrimitiveId.IsValid());

				INC_MEMORY_STAT_BY(STAT_PrimitiveInfoMemory, sizeof(*PrimitiveSceneInfo) + SceneProxy->GetMemoryFootprint());

				SceneInfosRW[ScenePrimitiveId] = PrimitiveSceneInfo;
				ProxiesRW[ScenePrimitiveId] = SceneProxy;
				TransformsRW[ScenePrimitiveId] = SceneProxy->GetLocalToWorld();
				PrimitiveData.AlwaysVisible.Set(ScenePrimitiveId, SceneProxy->IsAlwaysVisible());

				SceneProxy->CreateUniformBuffer();

				PendingAddToSceneRW.MarkDirty(ScenePrimitiveId);
				QueueAddStaticMeshes(PrimitiveSceneInfo);
			}

			IF_RENDER_TRACING_ENABLED(RenderTracing::PrimitivesAddedToScene(*this, AddedPrimitiveSceneInfos));
		}
	}

	{
		// TODO: Translation step, until we can send this via state stream
		auto InstanceDataRW = PrimitiveData.InstanceData.GetWriteView();
		for (FPrimitiveSceneInfo* PrimitiveSceneInfo : AddedPrimitiveSceneInfos)
		{
			// We want the unsynchronized access here, as the responsibility passes to the primitive scene info.
			const FInstanceSceneDataBuffers* Buffers = PrimitiveSceneInfo->Proxy->GetInstanceSceneDataBuffers(FPrimitiveSceneProxy::EInstanceBufferAccessFlags::UnsynchronizedAndUnsafe);

			if (Buffers)
			{
				FPrimitiveInstanceData& PrimitiveInstanceData = InstanceDataRW[PrimitiveSceneInfo->GetSceneDataId()];
				PrimitiveInstanceData.BuffersInternal = Buffers;
				PrimitiveInstanceData.UpdateTaskInfo = PrimitiveSceneInfo->Proxy->GetInstanceDataUpdateTaskInfo();
			}
		}
	}

	// The primitives with an instance update whose transform this update applied (added primitives excluded). Their transform bounds
	// are at least as recent as their instance bounds: a transform written after the instances in a tick is newer, and one written
	// before them is written again by the instance update (UpdatePrimitiveInstances), with the bounds as the instances left them.
	// The instance update loop below leaves their streaming state to the transform update.
	TBitArray<SceneRenderingAllocator> TransformUpdatedMask(false, UpdatedInstances.Num() > 0 ? PrimitiveData.GetMaxId() : 0);

	{
		CSV_SCOPED_TIMING_STAT_EXCLUSIVE(UpdatePrimitiveTransform);
		SCOPE_CYCLE_COUNTER(STAT_UpdatePrimitiveTransformRenderThreadTime);

		auto TransformsRW = PrimitiveData.Transforms.GetWriteView();

		if (RenderConsumer)
		{
			RenderConsumer->ForeachDirtyComponents(
				[this, &GraphBuilder, &TransformsRW, &QueueAddToScene, &QueueAddStaticMeshes, &QueueFlushRuntimeVirtualTexture, &TransformUpdatedMask](const UE::StateStream::Primitive::FTransformComponent& ComponentData, const FPrimitiveContext& ConsumerContext)
			{
				const SceneData::FPrimitiveId ScenePrimitiveId = ConsumerContext.SceneDataId;
				FPrimitiveSceneInfo* PrimitiveSceneInfo = PrimitiveData.SceneInfos[ScenePrimitiveId];
				FPrimitiveSceneProxy* PrimitiveSceneProxy = PrimitiveSceneInfo->Proxy;

				const FBoxSphereBounds& WorldBounds = ComponentData.WorldBounds;
				const FBoxSphereBounds& LocalBounds = ComponentData.LocalBounds;
				const FMatrix& LocalToWorld = ComponentData.LocalToWorld;
				const FVector& AttachmentRootPosition = ComponentData.AttachmentRootPosition;

				FScopeCycleCounter Context(PrimitiveSceneProxy->GetStatId());

				// An added primitive already has this transform, and its streaming state with it (BeginUpdateScenePrimitives set both before the add path
				// queued it for the scene and its static meshes), and the runtime virtual textures flush every added primitive.
				if (PrimitiveData.DirtyState.IsAdded(ScenePrimitiveId))
				{
					return;
				}

				const bool bUpdateStaticDrawLists = !PrimitiveSceneProxy->StaticElementsAlwaysUseProxyPrimitiveUniformBuffer();

				if (QueueAddToScene(ScenePrimitiveId))
				{
					if (bUpdateStaticDrawLists)
					{
						QueueAddStaticMeshes(PrimitiveSceneInfo);
					}
				}

				QueueFlushRuntimeVirtualTexture(ScenePrimitiveId);

				// Update the primitive transform.
				PrimitiveSceneProxy->SetTransform(GraphBuilder.RHICmdList, LocalToWorld, WorldBounds, LocalBounds, AttachmentRootPosition);
				TransformsRW[ScenePrimitiveId] = LocalToWorld;

				FSimpleStreamableAssetManager::UpdateStreamingState(PrimitiveSceneProxy, LocalToWorld, WorldBounds);
				if (TransformUpdatedMask.Num() > 0)
				{
					TransformUpdatedMask[ScenePrimitiveId.GetIndex()] = true;
				}

				// If the primitive has static mesh elements, it should have returned true from ShouldRecreateProxyOnUpdateTransform!
				// A queued rebuild still holds its old meshes here; RemoveStaleDrawState releases them before the build task.
				check(!(bUpdateStaticDrawLists && GetExtension<FStaticMeshSceneExtension>().GetStaticMeshes()[ScenePrimitiveId].Meshes.Num() > 0) || PrimitiveData.PendingAddStaticMeshes.IsDirty(ScenePrimitiveId));
			});
		}
	}


	// Updating step of instance update. Note that instance IDs are not allocated at this point.
	{
		CSV_SCOPED_TIMING_STAT_EXCLUSIVE(UpdatePrimitiveInstances);
		SCOPE_CYCLE_COUNTER(STAT_UpdatePrimitiveInstanceRenderThreadTime);

		auto InstanceDataAllocations = PrimitiveData.InstanceDataAllocations.GetReadView();
		auto GPUSceneDirtyRW = PrimitiveData.GPUSceneDirty.GetWriteView();
		auto InstanceDataRW = PrimitiveData.InstanceData.GetWriteView();
		for (const FPrimitiveInstanceUpdate& UpdateInstance : UpdatedInstances)
		{
			const SceneData::FPrimitiveId ScenePrimitiveId = UpdateInstance.ScenePrimitiveId;
			FPrimitiveSceneInfo* PrimitiveSceneInfo = PrimitiveData.SceneInfos[ScenePrimitiveId];
			FPrimitiveSceneProxy* PrimitiveSceneProxy = PrimitiveSceneInfo->Proxy;
			FScopeCycleCounter Context(PrimitiveSceneProxy->GetStatId());

			QueueFlushRuntimeVirtualTexture(ScenePrimitiveId);

			// TODO: no need to do this if only the payload size changed, we only need it because the MDC stores the instance count!
			//       Better yet: don't update MDCs on instance data change as we can pull it from elsewhere.
			const FInstanceDataAllocation& InstanceDataAllocation = InstanceDataAllocations[ScenePrimitiveId];
			const bool bInstanceDataAllocationChanged = InstanceDataAllocation.InstanceSceneDataOffset == INDEX_NONE;
			const bool bUpdateStaticDrawLists = !PrimitiveSceneProxy->StaticElementsAlwaysUseProxyPrimitiveUniformBuffer()
				// Re-cache if instance count changed & it is not promising to get instance count from the Scene OR it is Nanite (which does not have MDCs anyway and is GPU-Driven)
				|| (bInstanceDataAllocationChanged && !PrimitiveSceneProxy->DoesMeshBatchesUseSceneInstanceCount() && !PrimitiveSceneProxy->IsNaniteMesh());

			QueueAddToScene(ScenePrimitiveId);

			// If it was not queued to add the static meshes, do so now (this may happen if e.g., a transform update happened in the same frame)
			if (bUpdateStaticDrawLists)
			{
				QueueAddStaticMeshes(PrimitiveSceneInfo);
			}

#if RHI_RAYTRACING
			if (!PrimitiveData.PendingAddStaticMeshes.IsDirty(ScenePrimitiveId))
			{
				UpdateCachedRayTracingState(PrimitiveSceneProxy);
			}
#endif

			// Update the Proxy's data.
			PrimitiveSceneProxy->UpdateInstances_RenderThread(GraphBuilder.RHICmdList, UpdateInstance.WorldBounds, UpdateInstance.LocalBounds);

			// Instance changes (added, removed or moved instances) change the primitive bounds without a transform update. Forward
			// them to the simple streamable asset manager, which otherwise keeps the bounds the primitive was registered with.
			// The transforms of this scene update are already applied, so the proxy's LocalToWorld is current. Also done for
			// primitives added in this update: SSAM registered them on the game thread, possibly before these instances
			// changed, and that registration is queued ahead of this update. Skipped for GPU scene defrag relocations
			// (bounds unchanged), and when this update applied the primitive's transform: the transform update already sent
			// bounds at least as recent (see TransformUpdatedMask).
			if (!UpdateInstance.bForceReallocate && !TransformUpdatedMask[ScenePrimitiveId.GetIndex()])
			{
				FSimpleStreamableAssetManager::UpdateStreamingState(PrimitiveSceneProxy, PrimitiveSceneProxy->GetLocalToWorld(), UpdateInstance.WorldBounds);
			}

			// Note, we are marking Dirty explicitly because the data itself is being updated through async tasks (the pointer stays the same).
			InstanceDataRW.MarkDirty(ScenePrimitiveId);

			// TODO: determine if this is needed (perhaps GPU-Scene can track other signals).
			if (!bInstanceDataAllocationChanged)
			{
				GPUSceneDirtyRW.MarkDirty(ScenePrimitiveId);
			}
		}
	}

	TArray<SceneData::FPrimitiveId> StaticMeshRebuilds;
	{
		FScopeLock Lock(&PendingStaticMeshRebuildsLock);
		StaticMeshRebuilds = MoveTemp(PendingStaticMeshRebuilds);
	}
	if (StaticMeshRebuilds.Num() > 0)
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(StaticMeshRebuilds);
		CSV_CUSTOM_STAT(MaterialInstance, StaticMeshRebuilds, StaticMeshRebuilds.Num(), ECsvCustomStatOp::Accumulate);
		for (const SceneData::FPrimitiveId ScenePrimitiveId : StaticMeshRebuilds)
		{
			// PersistentToPackedIndexMap regrows uninitialized, so a destroyed primitive's persistent index can resolve to garbage: confirm the primitive still owns the slot.
			FPrimitiveSceneInfo* SceneInfo = GetPrimitiveSceneInfo(ScenePrimitiveId);
			if (SceneInfo
				&& SceneInfo->GetSceneDataId() == ScenePrimitiveId
				&& !SceneInfo->bPendingDelete)
			{
				// Marking PendingAddStaticMeshes dirty is enough for a full rebuild: FStaticMeshSceneExtension::ProcessPendingUpdates
				// removes the stale draw state for dirty primitives before AddStaticMeshes re-bakes them. Already-dirty primitives are skipped inside.
				QueueAddStaticMeshes(SceneInfo);
#if RHI_RAYTRACING
				// Dynamic-ray-tracing proxies (WPO static meshes, splines) cache mesh batches across frames on the proxy itself, which
				// the static-mesh rebuild does not touch; invalidate regardless of the dirty state or ray tracing keeps the old values.
				SceneInfo->Proxy->InvalidateCachedRayTracingMaterials();
#endif
			}
		}
	}

	// Mark the InstanceData dirty for the primitives given a GPU-Scene writer.
	{
		auto InstanceDataRW = PrimitiveData.InstanceData.GetWriteView();
		if (RenderConsumer)
		{
			RenderConsumer->ForeachDirtyComponents(
				[&InstanceDataRW](const UE::StateStream::Primitive::FInstanceComputeComponent&, const FPrimitiveContext& ConsumerContext)
			{
				// The compute update will produce GPU-side instance data changes, so we mark InstanceData dirty.
				// The actual writers are executed during GPU-Scene update.
				InstanceDataRW.MarkDirty(ConsumerContext.SceneDataId);
			});
		}
	}

	// Only QueueAddStaticMeshes writes this, lock to avoid unexpected writes later.
	PrimitiveData.PendingAddStaticMeshes.LockDirty();

	// Determine whether the always-visible fast path is active for this frame.
	// TODO: Support skip always visible in the editor (need to handle dynamic relevance)
	bSkipAlwaysVisible = !GIsEditor && GVisibilitySkipAlwaysVisible != 0 && PrimitiveData.AlwaysVisible.AnyValueSet();

	// Allocate all instance slots. Needs to happen after the instance data is updated since that may change the counts.
	GPUScene.AllocateGPUSceneInstances();

	if (PrimitiveData.PendingAddToScene.AreAnyDirty())
	{
		ProcessPendingPrimitiveAddToScene();
	}

	{
		auto CustomOcclusionBoundsSlacksRW = PrimitiveData.CustomOcclusionBoundsSlacks.GetWriteView();
		if (RenderConsumer)
		{
			RenderConsumer->ForeachDirtyComponents(
				[&CustomOcclusionBoundsSlacksRW](const UE::StateStream::Primitive::FOcclusionBoundsComponent& ComponentData, const FPrimitiveContext& ConsumerContext)
			{
				// TODO: remove when the slack is 0.0f
				CustomOcclusionBoundsSlacksRW[ConsumerContext.SceneDataId] = ComponentData.OcclusionBoundsSlack;
			});
		}
	}

	LevelCommandExtension.OnPostSceneUpdate();

	SceneUpdateChangeSetStorage.AddedPrimitiveIds.Reserve(AddedPrimitiveSceneInfos.Num());
	for (FPrimitiveSceneInfo* PrimitiveSceneInfo : AddedPrimitiveSceneInfos)
	{
		SceneUpdateChangeSetStorage.AddedPrimitiveIds.Add(PrimitiveSceneInfo->GetSceneDataId());
	}

#if RHI_RAYTRACING
	if (RayTracingSceneExtension)
	{
		RayTracingSceneExtension->RayTracingSBT.FlushAllocationsToClear(GraphBuilder.RHICmdList);
	}
#endif // RHI_RAYTRACING

	{
		// Applied before SceneExtensionsUpdaters.PostSceneUpdate so they observe the values through PrimitiveBounds dirty tracking.
		auto PrimitiveBoundsRW = PrimitiveData.PrimitiveBounds.GetWriteView();

		if (RenderConsumer)
		{
			RenderConsumer->ForeachDirtyComponents(
				[this, &PrimitiveBoundsRW](const UE::StateStream::Primitive::FDrawDistanceComponent& ComponentData, const FPrimitiveContext& ConsumerContext)
			{
				const SceneData::FPrimitiveId ScenePrimitiveId = ConsumerContext.SceneDataId;
				FPrimitiveSceneProxy* SceneProxy = PrimitiveData.SceneInfos[ScenePrimitiveId]->Proxy;
				SceneProxy->SetDrawDistance_RenderThread(ComponentData.MinDrawDistance, ComponentData.MaxDrawDistance, ComponentData.VirtualTextureMaxDrawDistance);

				FPrimitiveBounds& Bounds = PrimitiveBoundsRW[ScenePrimitiveId];
				Bounds.MinDrawDistance = SceneProxy->GetMinDrawDistance();
				Bounds.MaxDrawDistance = SceneProxy->GetMaxDrawDistance();
				Bounds.MaxCullDistance = SceneProxy->GetMaxDrawDistance();
			});
		}
	}

	{
		auto GPUSceneDirtyRW = PrimitiveData.GPUSceneDirty.GetWriteView();
		auto UniformBufferDirtyRW = PrimitiveData.PrimitivesNeedingUniformBufferUpdate.GetWriteView();
		if (RenderConsumer)
		{
			RenderConsumer->ForeachDirtyComponents(
				[this, &GPUSceneDirtyRW, &UniformBufferDirtyRW](const UE::StateStream::Primitive::FInstanceCullDistanceComponent& ComponentData, const FPrimitiveContext& ConsumerContext)
			{
				const SceneData::FPrimitiveId ScenePrimitiveId = ConsumerContext.SceneDataId;
				PrimitiveData.SceneInfos[ScenePrimitiveId]->Proxy->SetInstanceCullDistance_RenderThread(ComponentData.StartCullDistance, ComponentData.EndCullDistance);

				GPUSceneDirtyRW.MarkDirty(ScenePrimitiveId);
				UniformBufferDirtyRW.MarkDirty(ScenePrimitiveId);
			});
		}
	}

	SceneExtensionsUpdaters.PostSceneUpdate(GraphBuilder, SceneUpdateChangeSetStorage.GetPostUpdateSet());
	if (RendererModuleExtensions)
	{
		RendererModuleExtensions->PostSceneUpdate(*this, GraphBuilder);
	}

	const bool bAsyncCacheMeshDrawCommands = EnumHasAnyFlags(Parameters.AsyncOps, EUpdateAllPrimitiveSceneInfosAsyncOps::CacheMeshDrawCommands) && GRHISupportsMultithreadedShaderCreation;

	FStaticMeshSceneExtension& StaticMeshExtension = GetExtension<FStaticMeshSceneExtension>();

	{
		SCOPED_NAMED_EVENT(MarkStaticMeshUpdates, FColor::Emerald);

		if (GetExtension<FReflectionEnvironmentSceneExtension>().UpdateCachedSkyLightState())
		{
			bScenesPrimitivesNeedStaticMeshElementUpdate = true;
		}

		if (Parameters.ViewUpdateChangeSet && Parameters.ViewUpdateChangeSet->bIsRequiresDebugMaterialChanged)
		{
			UE_CLOGF(!GIsEditor, LogRenderer, Log, "Forcing update for all mesh draw commands: Scene view debug rendering change");
			bScenesPrimitivesNeedStaticMeshElementUpdate = true;
		}

		if (GVRSImageManager.GetNeedStaticMeshUpdate())
		{
			UE_CLOGF(!GIsEditor, LogRenderer, Log, "Forcing update for all mesh draw commands: Variable rate shading toggled");
			bScenesPrimitivesNeedStaticMeshElementUpdate = true;

			GVRSImageManager.SetNeedStaticMeshUpdate(false);
		}

		if (bScenesPrimitivesNeedStaticMeshElementUpdate)
		{
			PrimitiveData.PrimitivesNeedingStaticMeshUpdate.MarkAllDirty();

			bScenesPrimitivesNeedStaticMeshElementUpdate = false;
		}
	}

	// The LPI task may mark PrimitivesNeedingStaticMeshUpdate after this point, but those will accumulate and be processed next frame
	// This means it can run independently of the read (which reads the current frame state).
	PrimitiveData.PrimitivesNeedingStaticMeshUpdate.LockDirty(SceneData::EDirtyLockMode::LockAndAccumulate);

	// The dirty masks are final process pending static mesh updates.
	UE::Tasks::FTask AddStaticMeshesTask = StaticMeshExtension.ProcessPendingUpdates(GraphBuilder, { UpdateUniformExpressionsTask, SkeletalMeshSubmitData->GetInlineTask() }, bAsyncCacheMeshDrawCommands);

	if (RuntimeVirtualTextureExtension)
	{
		RuntimeVirtualTextureExtension->AddUpdateLodInfoTask(GraphBuilder, AddStaticMeshesTask);
	}

	{
		auto LightPrimitivePairTaskParameters = LightSceneData.MakeParameters()
			.Read(LightSceneData.LightSceneInfoCompact)
			.Read(PrimitiveData.SceneInfos)
			.Read(PrimitiveData.PrimitiveSceneProxies)
			.Read(PrimitiveData.PrimitiveBounds)
			.Read(PrimitiveData.PrimitiveFlagsCompact)
			.Read(PrimitiveData.PendingAddToScene);

		UE::Shadow::FLightPrimitivePairSceneExtension& LightPrimitivePairs = GetExtension<UE::Shadow::FLightPrimitivePairSceneExtension>();
		if (LightPrimitivePairs.ShouldRequestStaticMeshUpdates())
		{
			// A new mobile local light pair requests a static mesh update.
			LightPrimitivePairTaskParameters.Write(PrimitiveData.PrimitivesNeedingStaticMeshUpdate);
		}

		LightPrimitivePairTask = SceneData::AddSetupTask(GraphBuilder, LightPrimitivePairTaskParameters, { .bCondition = EnumHasAnyFlags(Parameters.AsyncOps, EUpdateAllPrimitiveSceneInfosAsyncOps::CreateLightPrimitiveInteractions) }, [this, &LightPrimitivePairs]
		{
			SCOPED_NAMED_EVENT(UpdateLightPrimitivePairs, FColor::Emerald);

			auto Filter = PrimitiveData.MakeFilter()
				.Dirty(PrimitiveData.PendingAddToScene);

			// Primitives without a lighting channel are not members. Moved members keep the pairs they still form.
			for (SceneData::FPrimitiveId Id : PrimitiveData.GetIdView(Filter))
			{
				FPrimitiveSceneInfo& PrimitiveSceneInfo = GetPrimitiveSceneInfoChecked(Id);
				if (LightPrimitivePairs.HasPrimitive(Id))
				{
					LightPrimitivePairs.UpdatePrimitive(PrimitiveSceneInfo);
				}
				else if (PrimitiveSceneInfo.Proxy->GetLightingChannelMask() != 0)
				{
					LightPrimitivePairs.AddPrimitive(PrimitiveSceneInfo);
				}
			}
		});
	}

	SceneExtensionsUpdaters.PostStaticMeshUpdate(GraphBuilder);
	if (RendererModuleExtensions)
	{
		RendererModuleExtensions->PostStaticMeshUpdate(*this, GraphBuilder);
	}

#if RHI_RAYTRACING
	if (IsRayTracingEnabled(GetShaderPlatform()))
	{
		Nanite::GRayTracingManager.PostSceneUpdate(GraphBuilder);
	}
#endif
	CacheMeshDrawCommandsTask = StaticMeshExtension.LaunchCacheMeshDrawCommandsTask(GraphBuilder, { AddStaticMeshesTask, IsMobilePlatform(GetShaderPlatform()) ? LightPrimitivePairTask : UE::Tasks::FTask() }, bAsyncCacheMeshDrawCommands);

#if RHI_RAYTRACING
	if (RayTracingSceneExtension != nullptr && IsRayTracingEnabled(GetShaderPlatform()))
	{
		SceneData::FParameters Params = PrimitiveData.MakeParameters()
			.Read(RayTracingSceneExtension->CachedRayTracingData)
			.Read(RayTracingSceneExtension->PrimitiveRayTracingDatas)
			.Read(RayTracingSceneExtension->RelevantToPathTracing)
			.Read(RayTracingSceneExtension->PrimitiveRayTracingGroupIds)
			.Read(PrimitiveData.PendingAddStaticMeshes)
			.Read(PrimitiveData.PrimitivesNeedingStaticMeshUpdate)
			.Read(PrimitiveData.InstanceDataAllocations)
			.Read(PrimitiveData.SceneInfos)
			.Read(PrimitiveData.IsDrawnChanged)
			.Read(PrimitiveData.LightingChannelMask);

		if (IndirectLightingExtension)
		{
			// Cached ray tracing mesh commands embed the indirect lighting cache uniform buffer so declare that read like the raster path does.
			Params.Read(IndirectLightingExtension->GetUniformBuffersArray());
			Params.Read(IndirectLightingExtension->GetAllocationsArray());
		}

		CacheRayTracingPrimitivesTask = SceneData::AddProcessingTask(Params,
			{
				.Prerequisites = { AddStaticMeshesTask },
				.bCondition = bAsyncCacheMeshDrawCommands,
			},
			[this]
			{
				FPrimitiveSceneInfo::UpdateCachedRayTracingData(this);
			});
	}
	else
	{
		CacheRayTracingPrimitivesTask = {};
	}
#endif // RHI_RAYTRACING

	{
		auto UniformBufferDirtyRW = PrimitiveData.PrimitivesNeedingUniformBufferUpdate.GetWriteView();
		auto GPUSceneDirtyRW = PrimitiveData.GPUSceneDirty.GetWriteView();
		if (RenderConsumer)
		{
			RenderConsumer->ForeachDirtyComponents(
				[this, &UniformBufferDirtyRW, &GPUSceneDirtyRW](const UE::StateStream::Primitive::FCustomDataComponent& ComponentData, const FPrimitiveContext& ConsumerContext)
			{
				const SceneData::FPrimitiveId ScenePrimitiveId = ConsumerContext.SceneDataId;
				FPrimitiveSceneProxy* PrimitiveSceneProxy = PrimitiveData.SceneInfos[ScenePrimitiveId]->Proxy;
				FScopeCycleCounter Context(PrimitiveSceneProxy->GetStatId());
				PrimitiveSceneProxy->CustomPrimitiveData = ComponentData.CustomPrimitiveData;
				UniformBufferDirtyRW.MarkDirty(ScenePrimitiveId);
				GPUSceneDirtyRW.MarkDirty(ScenePrimitiveId);
			});
		}
	}

	FSkinningSceneExtension::FUpdater& SkinningUpdater = SceneExtensionsUpdaters.GetUpdater<FSkinningSceneExtension::FUpdater>();

	{
		// TODO: Convert the skinning updater to iterate the dirty masks directly and retire this conversion.
		TArray<FPrimitiveSceneInfo*, SceneRenderingAllocator>& SceneInfosWithStaticDrawListUpdate = *GraphBuilder.AllocObject<TArray<FPrimitiveSceneInfo*, SceneRenderingAllocator>>();
		{
			const auto SceneInfosView = PrimitiveData.SceneInfos.GetReadView();
			auto IdView = PrimitiveData.GetIdView(PrimitiveData.MakeFilter()
				.Dirty(PrimitiveData.PendingAddStaticMeshes)
				.Dirty(PrimitiveData.PrimitivesNeedingStaticMeshUpdate));

			SceneInfosWithStaticDrawListUpdate.Reserve(IdView.GetUpperBoundCount());
			for (SceneData::FPrimitiveId ScenePrimitiveId : IdView)
			{
				if (FPrimitiveSceneInfo* SceneInfo = SceneInfosView[ScenePrimitiveId])
				{
					SceneInfosWithStaticDrawListUpdate.Add(SceneInfo);
				}
			}
		}

		SkinningUpdater.PostMeshUpdate(GraphBuilder, SceneInfosWithStaticDrawListUpdate, SkeletalMeshSubmitData);
	}

	if (Parameters.Callbacks.PostStaticMeshUpdate)
	{
		Parameters.Callbacks.PostStaticMeshUpdate(AddStaticMeshesTask);
	}

	// Captured before GPUScene.Update consumes and resets the flag; gates the uniform-buffer validation below.
	const bool bGPUSceneUpdatedAllPrimitives = GPUScene.bUpdateAllPrimitives;

	{
		RDG_CSV_STAT_EXCLUSIVE_SCOPE(GraphBuilder, UpdateGPUScene);
		RDG_EVENT_SCOPE_STAT(GraphBuilder, GPUSceneUpdate, "GPUSceneUpdate");

		GPUScene.Update(GraphBuilder, Parameters.GPUSceneUpdateTaskPrerequisites, SceneExtensionsUpdaters);
	}

	// Launches the task retiring the frame's state stream ticks, which runs after every reader task launched before it that declared ConsumerFrame.
	// Every read of the stream, inline or task, must come before this point: a reader launched after it runs after the retirement.
	if (FStateStreamSceneExtension* StateStreamExtension = GetExtensionPtr<FStateStreamSceneExtension>())
	{
		StateStreamExtension->GarbageCollectStateStreamData();
	}

	{
		SCOPED_NAMED_EVENT(UpdateUniformBuffers, FColor::Emerald);

		PrimitiveData.PrimitivesNeedingUniformBufferUpdate.LockDirty(SceneData::EDirtyLockMode::LockAndAccumulate);

#if DO_CHECK
		if (!bGPUSceneUpdatedAllPrimitives)
		{
			// Historically coupled, (PrimitivesNeedingUniformBufferUpdate fed GPU scene update) make sure nothing is accidentally setting one but don't reach the other.
			auto Filter = PrimitiveData.MakeFilter()
				.Dirty(PrimitiveData.PrimitivesNeedingUniformBufferUpdate);

			for (SceneData::FPrimitiveId Id : PrimitiveData.GetIdView(Filter))
			{
				checkf(PrimitiveData.GPUSceneDirty.IsDirty(Id) || PrimitiveData.Transforms.IsDirty(Id) || PrimitiveData.DirtyState.IsAdded(Id),
					TEXT("Primitive marked for uniform buffer update without a matching GPU-Scene update."));
			}
		}
#endif // DO_CHECK

		// Runs after GPUScene.Update so the lightmap allocations read by BuildUniformShaderParameters are final
		// (added primitives get their allocation there), and so the declared read does not stall the allocator.
		auto Params = PrimitiveData.MakeParameters()
			.Read(PrimitiveData.PrimitivesNeedingUniformBufferUpdate)
			.Read(PrimitiveData.PrimitiveSceneProxies)
			.Read(PrimitiveData.InstanceDataAllocations)
			.Read(GPUScene.LightmapDataAllocations);

		SceneData::AddCommandListSetupTask(GraphBuilder, Params, [this](FRHICommandList& RHICmdList)
		{
			SCOPED_NAMED_EVENT(AsyncUpdateUniformBuffers, FColor::Emerald);
			FRHICommandListScopedFence ScopedFence(RHICmdList);

			const auto PrimitiveSceneProxies = PrimitiveData.PrimitiveSceneProxies.GetReadView();

			auto Filter = PrimitiveData.MakeFilter()
				.Dirty(PrimitiveData.PrimitivesNeedingUniformBufferUpdate)
				.IncludeAdded();

			for (SceneData::FPrimitiveId Id : PrimitiveData.GetIdView(Filter))
			{
				PrimitiveSceneProxies[Id]->UpdateUniformBuffer(RHICmdList);
			}
		});
	}

	SceneExtensionsUpdaters.PostGPUSceneUpdate(GraphBuilder);
	if (RendererModuleExtensions)
	{
		RendererModuleExtensions->PostGPUSceneUpdate(*this, GraphBuilder);
	}

	const FGameTime* SkinningTime = Parameters.ViewUpdateChangeSet ? &Parameters.ViewUpdateChangeSet->CurrentTime : Parameters.Time;
	SkinningUpdater.PerformSkinningSceneUpdate(GraphBuilder, SkinningTime);

	DeletePrimitiveSceneInfoTask = GraphBuilder.AddSetupTask([DeletedPrimitiveSceneInfos = MoveTemp(DeletedPrimitiveSceneInfos)]
	{
		SCOPED_NAMED_EVENT(FScene_DeletePrimitiveSceneInfo, FColor::Red);
		for (FPrimitiveSceneInfo* PrimitiveSceneInfo : DeletedPrimitiveSceneInfos)
		{
			// free the primitive scene proxy.
			delete PrimitiveSceneInfo->Proxy;
			delete PrimitiveSceneInfo;
		}
	});

	GetExtension<FComputeTaskSceneExtension>().SubmitComputeWork(GraphBuilder, ComputeTaskExecutionGroup::EndOfFrameUpdate);

	AddStaticMeshesTask.Wait();

	if (Parameters.ViewUpdateChangeSet || Parameters.Time)
	{
		LastTimedUpdateFrameCounter = GFrameCounterRenderThread;
	}

	TRACE_COUNTER_SET(SceneLights, LightSceneData.Num());
	TRACE_COUNTER_SET(ScenePrimitives, PrimitiveData.Num());
	TRACE_COUNTER_SET(ScenePrimitivesArrayMax, GetMaxPersistentPrimitiveIndex());

#if DO_GUARD_SLOW
	for (const FPrimitiveSceneInfo* PrimitiveSceneInfo : PrimitiveData.SceneInfos.GetReadView())
	{
		checkSlow(PrimitiveSceneInfo->ScenePrimitiveId.Index != INDEX_NONE);
	}
#endif
}

void FScene::AddGPUSkinCacheAsyncComputeWait(FRDGBuilder& GraphBuilder) const
{
	if (GPUSkinCache)
	{
		GPUSkinCache->AddAsyncComputeWait(GraphBuilder);
	}
}

FSceneInterface* FRendererModule::AllocateScene(UWorld* World, bool bInRequiresHitProxies, bool bCreateFXSystem)
{
	LLM_SCOPE(ELLMTag::SceneRender);
	check(IsInGameThread());

	// Create a full fledged scene if we have something to render.
	if (GIsClient && FApp::CanEverRender() && !GUsingNullRHI)
	{
		FScene* NewScene = new FScene(World, bInRequiresHitProxies, GIsEditor && (!World || !World->IsGameWorld()), bCreateFXSystem);
		NewScene->OwningModule = this;
		AllocatedScenes.Add(NewScene);
		return NewScene;
	}
	// And fall back to the no-op implementation for commandlets and dedicated server.
	else
	{
		return CreateNullScene(World, bCreateFXSystem);
	}
}

void FRendererModule::RemoveScene(FSceneInterface* Scene)
{
	check(IsInGameThread());
	SceneRemovedEvent.Broadcast(Scene);
	AllocatedScenes.Remove(Scene);
}

void FRendererModule::DetachScene(FScene& Scene)
{
	check(IsInGameThread());
	check(Scene.OwningModule == this);
	Scene.OwningModule = nullptr;
	AllocatedScenes.Remove(&Scene);
}

FSceneRemovedEvent::RegistrationType& FRendererModule::GetSceneRemovedEvent()
{
	return SceneRemovedEvent;
}

void UpdateStaticMeshesForMaterials(const TArray<const FMaterial*>& MaterialResourcesToUpdate)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(UpdateStaticMeshesForMaterials);

	TArray<UMaterialInterface*> UsedMaterials;
	TSet<UMaterialInterface*> UsedMaterialsDependencies;

	FObjectCacheContextScope ObjectCacheScope;

	TMap<FScene*, TArray<FPrimitiveSceneInfo*>> UsedPrimitives;

	// Only set when called by a traced FMaterialUpdateContext.
	uint64 MaterialUpdateID = 0;
	IF_RENDER_TRACING_ENABLED(MaterialUpdateID = FMaterialUpdateContext::GetActiveTraceUpdateID());
	
	for (IPrimitiveComponent* PrimitiveComponent: ObjectCacheScope.GetContext().GetPrimitiveComponents())
	{		
		if (PrimitiveComponent->IsRenderStateCreated() && PrimitiveComponent->GetSceneProxy() && PrimitiveComponent->GetSceneProxy()->GetPrimitiveSceneInfo()->IsIndexValid())
		{
			UsedMaterialsDependencies.Reset();
			UsedMaterials.Reset();

			// Note: relying on GetUsedMaterials to be accurate, or else we won't propagate to the right primitives and the renderer will crash later
			// FPrimitiveSceneProxy::VerifyUsedMaterial is used to make sure that all materials used for rendering are reported in GetUsedMaterials			
			PrimitiveComponent->GetUsedMaterials(UsedMaterials);

			for (UMaterialInterface* UsedMaterial : UsedMaterials)
			{
				if (UsedMaterial)
				{
					UsedMaterial->GetDependencies(UsedMaterialsDependencies);
				}
			}

			if (UsedMaterialsDependencies.Num() > 0)
			{
				for (const FMaterial* MaterialResourceToUpdate : MaterialResourcesToUpdate)
				{
					UMaterialInterface* UpdatedMaterialInterface = MaterialResourceToUpdate->GetMaterialInterface();

					if (UpdatedMaterialInterface)
					{
						if (UsedMaterialsDependencies.Contains(UpdatedMaterialInterface))
						{
							FPrimitiveSceneProxy* SceneProxy = PrimitiveComponent->GetSceneProxy();
							FPrimitiveSceneInfo* SceneInfo = SceneProxy->GetPrimitiveSceneInfo();
							FScene* Scene = SceneInfo->Scene;
							TArray<FPrimitiveSceneInfo*>& SceneInfos = UsedPrimitives.FindOrAdd(Scene);
							SceneInfos.Add(SceneInfo);
							IF_RENDER_TRACING_ENABLED(RenderTracing::MaterialUpdateStaticMeshComponentSelected(MaterialUpdateID, *PrimitiveComponent, UsedMaterials));
							break;
						}
					}
				}
			}
		}
	}

	UE::RenderCommandPipe::FSyncScope SyncScope;

	// Marks the primitives only: the next scene update recaches them, once it has taken in the creations and releases sealed before it (a mark
	// on a primitive it removes is cleared with its id). No tick is sealed and no scene update runs here: a proxy build setting a missing
	// material usage flag (FMaterialUpdateContext) gets here between its entity's creation and its add command, which share one tick.
	ENQUEUE_RENDER_COMMAND(FUpdateStaticMeshesForMaterials)(
	[UsedPrimitives = MoveTemp(UsedPrimitives), MaterialUpdateID](FRHICommandListImmediate& RHICmdList) mutable
	{
		for (auto& SceneInfos : UsedPrimitives)
		{
			TArray<FPrimitiveSceneInfo*>& SceneInfoArray = SceneInfos.Value;
			SceneInfos.Key->GetExtension<FStaticMeshSceneExtension>().UpdateStaticMeshes(SceneInfoArray);
		}

#if UE_RENDER_TRACING_ENABLED
		int32 NumPrimitives = 0;
		for (const TPair<FScene*, TArray<FPrimitiveSceneInfo*>>& SceneInfos : UsedPrimitives)
		{
			NumPrimitives += SceneInfos.Value.Num();
		}

		RenderTracing::MaterialUpdateStaticMeshesQueued(MaterialUpdateID, NumPrimitives);
#endif
	});
}

void FRendererModule::UpdateStaticDrawListsForMaterials(const TArray<const FMaterial*>& Materials)
{
	// Update static meshes for a given set of materials in order to recache cached mesh draw commands.
	UpdateStaticMeshesForMaterials(Materials);
}

void FRendererModule::NotifyMaterialFallbackProxiesMaterialized(TConstArrayView<const UMaterialInterface*> MaterialInstances, bool bInvalidateDependents)
{
	check(IsInGameThread());

	for (FSceneInterface* SceneInterface : AllocatedScenes)
	{
		FScene* Scene = SceneInterface->GetRenderScene();
		if (!Scene)
		{
			continue;
		}

		// Taken right after the proxy publication: a bake that re-read a null proxy under this lock has already released it, so its entry is visible here.
		FScopeLock Lock(&Scene->MaterialFallbackDependents.Lock);
		for (const UMaterialInterface* Instance : MaterialInstances)
		{
			TSet<SceneData::FPrimitiveId> Dependents;
			if (Scene->MaterialFallbackDependents.DependentsByInstance.RemoveAndCopyValue(Instance, Dependents) && bInvalidateDependents)
			{
				FScopeLock RebuildsLock(&Scene->PendingStaticMeshRebuildsLock);
				Scene->PendingStaticMeshRebuilds.Reserve(Scene->PendingStaticMeshRebuilds.Num() + Dependents.Num());
				for (const SceneData::FPrimitiveId ScenePrimitiveId : Dependents)
				{
					Scene->PendingStaticMeshRebuilds.Add(ScenePrimitiveId);
				}
			}
		}
	}
}

FSceneViewStateInterface* FRendererModule::AllocateViewState(EShaderPlatform ShaderPlatform, FSceneViewStateInterface* ShareOriginTarget)
{
	return AllocateSceneViewState(ShaderPlatform, ShareOriginTarget);
}

TUniquePtr<ISceneRenderBuilder> FRendererModule::CreateSceneRenderBuilder(FSceneInterface* SceneInterface)
{
	return MakeUnique<FSceneRenderBuilder>(SceneInterface);
}

void FRendererModule::InvalidatePathTracedOutput(PathTracing::EInvalidateReason InvalidateReason)
{
	// AllocatedScenes is managed by the game thread

	// #jira UE-130700:
	// Because material updates call this function and could happen in parallel, we also allow the parallel game thread here.
	// We assume that no changes will be made to AllocatedScene during this time, otherwise locking would need to
	// be introduced (which could have performance implications). 

	check(IsInGameThread() || IsInParallelGameThread());
	for (FSceneInterface* Scene : AllocatedScenes)
	{
		Scene->InvalidatePathTracedOutput(InvalidateReason);
	}
}

uint32 FScene::GetFrameNumber() const
{
	if (IsInGameThread())
	{
		return SceneFrameNumber;
	}
	else
	{
		return SceneFrameNumberRenderThread;
	}
}

void FScene::IncrementFrameNumber()
{
	// Increment game-tread version
	++SceneFrameNumber;
	ENQUEUE_RENDER_COMMAND(SceneStartFrame)([this,NewNumber = SceneFrameNumber](FRHICommandListImmediate& RHICmdList)
	{
		SceneFrameNumberRenderThread = NewNumber;
	});
}
#if !(UE_BUILD_SHIPPING || UE_BUILD_TEST)
void FScene::DebugRender(TArrayView<FViewInfo> Views)
{
	// TODO: debug rendering should move to the renderer
	if (FVirtualShadowScene* ShadowScene = GetExtensionPtr<FVirtualShadowScene>())
	{
		ShadowScene->DebugRender(Views);
	}
}
#endif

bool FScene::AddCustomRenderPass(const FSceneViewFamily* ViewFamily, const FCustomRenderPassRendererInput& CustomRenderPassInput)
{
	CustomRenderPassRendererInputs.Add(CustomRenderPassInput);
	return true;
}

FVirtualShadowMapArrayCacheManager* FScene::GetVirtualShadowMapCache()
{
	return GetExtensionPtr<FVirtualShadowMapArrayCacheManager>();
}
