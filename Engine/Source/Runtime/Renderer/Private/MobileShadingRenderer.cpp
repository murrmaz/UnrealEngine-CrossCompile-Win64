// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

/*=============================================================================
	MobileShadingRenderer.cpp: Scene rendering code for ES3/3.1 feature level.
=============================================================================*/

#include "CoreMinimal.h"
#include "Algo/AnyOf.h"
#include "BlendableManager.h"
#include "ClearQuad.h"
#include "VolumetricFog.h"
#include "CommonRenderResources.h"
#include "Decals/DecalRendering.h"
#include "Containers/ArrayView.h"
#include "Containers/SparseSet.h"
#include "Containers/StaticArray.h"
#include "Containers/StridedView.h"
#include "CustomRenderPassSceneCapture.h"
#include "DataDrivenShaderPlatformInfo.h"
#include "DBufferTextures.h"
#include "DebugViewModeHelpers.h"
#include "DebugViewModeRendering.h"
#include "Decals/DecalRenderingCommon.h"
#include "Decals/DecalSceneExtension.h"
#include "DepthCopy.h"
#include "DirectionalLightSceneExtension.h"
#include "DepthRendering.h"
#include "DistanceFieldAmbientOcclusion.h"
#include "DistanceFieldLightingShared.h"
#include "Engine/BlendableInterface.h"
#include "SceneRenderDelegates.h"
#include "Engine/Scene.h"
#include "Engine/SpecularProfile.h"
#include "Engine/SubsurfaceProfile.h"
#include "Engine/ToonProfile.h"
#include "Engine/World.h"
#include "EngineModule.h"
#include "Experimental/ConcurrentLinearAllocator.h"
#include "FinalPostProcessSettings.h"
#include "FogRendering.h"
#include "FXSystem.h"
#include "GBufferInfo.h"
#include "GenerateMips.h"
#include "GlobalShader.h"
#include "GPUMessaging.h"
#include "GPUScene.h"
#include "GPUSortManager.h"
#include "GPUSortManagerSceneExtension.h"
#include "HairStrands/HairStrandsData.h"
#include "HairStrands/HairStrandsRendering.h"
#include "HairStrandsInterface.h"
#include "HAL/IConsoleManager.h"
#include "HighResScreenshot.h"
#include "HitProxies.h"
#include "HZB.h"
#include "IESTextureManager.h"
#include "InstanceCulling/InstanceCullingContext.h"
#include "InstanceCulling/InstanceCullingManager.h"
#include "InstanceCulling/InstanceCullingOcclusionQuery.h"
#include "LightFunctionAtlas.h"
#include "LightGrid.h"
#include "LightSceneInfo.h"
#include "Lights/LightSceneProxy.h"
#include "LocalFogVolumeRendering.h"
#include "LogRenderer.h"
#include "Logging/LogMacros.h"
#include "Materials/MaterialInterface.h"
#include "Materials/MaterialRenderProxy.h"
#include "MaterialSceneTextureId.h"
#include "MaterialShared.h"
#include "Math/Color.h"
#include "MeshDrawCommands.h"
#include "MeshMaterialShader.h"
#include "MeshPassProcessor.h"
#include "Misc/ScopeExit.h"
#include "MobileBasePassRendering.h"
#include "MobileDeferredShadingPass.h"
#include "MobileDistortionPass.h"
#include "MobileFogRendering.h"
#include "MobileSeparateTranslucencyPass.h"
#include "MobileSSR.h"
#include "MultiGPU.h"
#include "OIT/OIT.h"
#include "PipelineStateCache.h"
#include "PlanarReflectionSceneProxy.h"
#include "PostProcess/AlphaInvert.h"
#include "Visualization/CSMOverlayVisualization.h"
#include "Visualization/DebugViewModeVisualization.h"
#include "PostProcess/PostProcessAmbientOcclusionMobile.h"
#include "PostProcess/PostProcessCombineLUTs.h"
#include "PostProcess/PostProcessCompositeDebugPrimitives.h"
#include "PostProcess/PostProcessEyeAdaptation.h"
#include "PostProcess/PostProcessing.h"
#include "PostProcess/PostProcessMaterial.h"
#include "PostProcess/PostProcessMaterialEndpoints.h"
#include "PostProcess/MobilePostProcessInputs.h"
#include "PostProcess/PostProcessTonemap.h"
#include "PostProcess/SceneFilterRendering.h"
#include "ProfilingDebugging/CsvProfiler.h"
#include "RectLightTextureManager.h"
#include "ReflectionEnvironment.h"
#include "RenderCore.h"
#include "RendererInterface.h"
#include "RendererModule.h"
#include "RenderGraphBuilder.h"
#include "RenderGraphUtils.h"
#include "Rendering/CustomRenderPass.h"
#include "RenderResource.h"
#include "RenderUtils.h"
#include "RHI.h"
#include "RHIBreadcrumbs.h"
#include "RHICommandList.h"
#include "RHIResources.h"
#include "RHIStaticStates.h"
#include "SceneCaptureRendering.h"
#include "SceneCulling/SceneCullingRenderer.h"
#include "SceneExtensions.h"
#include "SceneInterface.h"
#include "SceneManagement.h"
#include "SceneOcclusion.h"
#include "ScenePrivate.h"
#include "LightSceneExtension.h"
#include "ReflectionEnvironmentSceneExtension.h"
#include "IndirectLightingSceneExtension.h"
#include "VolumetricLightmapSceneExtension.h"
#include "DistanceField/DistanceFieldSceneExtension.h"
#include "SkyLightSceneProxy.h"
#include "SceneRendering.h"
#include "SceneRenderTargetParameters.h"
#include "SceneTextureReductions.h"
#include "SceneTextures.h"
#include "SceneTexturesConfig.h"
#include "SceneUniformBuffer.h"
#include "SceneUtils.h"
#include "SceneView.h"
#include "SceneViewExtension.h"
#include "SceneVisibility.h"
#include "ScreenPass.h"
#include "ScreenRendering.h"
#include "Shader.h"
#include "ShaderParameterMacros.h"
#include "ShaderPrint.h"
#include "ShadingEnergyConservation.h"
#include "SingleLayerWaterRendering.h"
#include "SkyAtmosphereRendering.h"
#include "Stats/Stats.h"
#include "StereoRenderUtils.h"
#include "Substrate/Glint/GlintShadingLUTs.h"
#include "Substrate/Substrate.h"
#include "SystemTextures.h"
#include "TranslucencyPass.h"
#include "TranslucentPassResource.h"
#include "TranslucentRendering.h"
#include "UnrealClient.h"
#include "VariableRateShadingImageManager.h"
#include "VelocityRendering.h"
#include "ViewData.h"
#include "VirtualShadowMaps/VirtualShadowMapArray.h"
#include "VT/VirtualTextureFeedbackResource.h"
#include "VT/VirtualTextureSystem.h"
#include "VT/VirtualTextureVisualization.h"
#include "WaterInfoTextureRendering.h"
#include "SceneViewState.h"
#include "ShadowRendering.h"
#include "HairStrands/HairStrandsSceneExtension.h"
#include "Lumen/Lumen.h"
#include "Lumen/LumenSceneData.h"
#include "Lumen/LumenSceneRenderer.h"
#include "Lumen/LumenRadianceCacheInterpolation.h"
#include "Lumen/LumenTracingUtils.h"
#include "ScreenSpaceDenoise.h"
#include "ShowFlags/PostProcessShowFlags.h"
#include "ShowFlags/EditorShowFlags.h"
#include "ShowFlags/LightingShowFlags.h"
#include "ShowFlags/PrimitiveShowFlags.h"
#include "ShowFlags/VisualizeShowFlags.h"

CSV_DECLARE_CATEGORY_EXTERN(LightCount);

uint32 GetShadowQuality();

static TAutoConsoleVariable<int32> CVarMobileForceDepthResolve(
	TEXT("r.Mobile.ForceDepthResolve"),
	0,
	TEXT("0: Depth buffer is resolved by switching out render targets. (Default)\n")
	TEXT("1: Depth buffer is resolved by switching out render targets and drawing with the depth texture.\n"),
	ECVF_Scalability | ECVF_RenderThreadSafe);

static TAutoConsoleVariable<int32> CVarMobileAdrenoOcclusionMode(
	TEXT("r.Mobile.AdrenoOcclusionMode"),
	0,
	TEXT("0: Render occlusion queries after the base pass (default).\n")
	TEXT("1: Render occlusion queries after translucency and a flush, which can help Adreno devices in GL mode."),
	ECVF_RenderThreadSafe);

static TAutoConsoleVariable<int32> CVarMobileCustomDepthForTranslucency(
	TEXT("r.Mobile.CustomDepthForTranslucency"),
	1,
	TEXT(" Whether to render custom depth/stencil if any tranclucency in the scene uses it. \n")
	TEXT(" 0 = Off \n")
	TEXT(" 1 = On [default]"),
	ECVF_Scalability | ECVF_RenderThreadSafe);

TAutoConsoleVariable<int32> GAdrenoOcclusionUseFDM(
	TEXT("r.AdrenoOcclusionUseFDM"),
	0,
	TEXT("Use FDM with adreno occlusion mode"),
	ECVF_RenderThreadSafe);

DECLARE_GPU_STAT_NAMED(MobileSceneRender, TEXT("Mobile Scene Render"));
DECLARE_GPU_STAT_NAMED(CapMobileSceneRender, TEXT("Mobile Scene Render (Cap)"));

extern bool IsMobileEyeAdaptationEnabled(const FViewInfo& View);

struct FMobileCustomDepthStencilUsage
{
	bool bUsesCustomDepthStencil = false;
	// whether CustomStencil is sampled as a textures
	bool bSamplesCustomStencil = false;
};

static FMobileCustomDepthStencilUsage GetCustomDepthStencilUsage(const FViewInfo& View)
{
	FMobileCustomDepthStencilUsage CustomDepthStencilUsage;

	// Find out whether there are primitives will render in custom depth pass or just always render custom depth
	if ((View.bHasCustomDepthPrimitives || GetCustomDepthMode() == ECustomDepthMode::EnabledWithStencil))
	{
		// Find out whether CustomDepth/Stencil used in translucent materials
		if (CVarMobileCustomDepthForTranslucency.GetValueOnAnyThread() != 0)
		{
			CustomDepthStencilUsage.bUsesCustomDepthStencil = View.bUsesCustomDepth || View.bUsesCustomStencil;
			CustomDepthStencilUsage.bSamplesCustomStencil = View.bUsesCustomStencil;
		}

		if (!CustomDepthStencilUsage.bSamplesCustomStencil)
		{
			// Find out whether post-process materials use CustomDepth/Stencil lookups, including those rendered only for endpoints
			const FPostProcessRenderInputs& PostProcessRenderInputs = View.GetPostProcessRenderInputs();
			TArray<const FPostProcessMaterialRenderInput*, TInlineAllocator<16>> PostProcessMaterials;
			for (const FPostProcessMaterialRenderInput& PostProcessMaterial : PostProcessRenderInputs.Materials)
			{
				PostProcessMaterials.Add(&PostProcessMaterial);
			}
			for (const FRequestedPostProcessMaterial& RequestedMaterial : PostProcessRenderInputs.RequestedMaterials)
			{
				PostProcessMaterials.Add(&RequestedMaterial.Material);
			}

			for (const FPostProcessMaterialRenderInput* PostProcessMaterial : PostProcessMaterials)
			{
				const FMaterialRenderProxy* Proxy = PostProcessMaterial->MaterialProxy;
				check(Proxy);

				const FMaterial& Material = Proxy->GetIncompleteMaterialWithFallback(View.GetFeatureLevel());
				const FMaterialShaderMap* MaterialShaderMap = Material.GetRenderingThreadShaderMap();
				bool bUsesCustomDepth = MaterialShaderMap->UsesSceneTexture(PPI_CustomDepth);
				bool bUsesCustomStencil = MaterialShaderMap->UsesSceneTexture(PPI_CustomStencil);
				if (Material.IsStencilTestEnabled() || bUsesCustomDepth || bUsesCustomStencil)
				{
					CustomDepthStencilUsage.bUsesCustomDepthStencil |= true;
				}

				if (bUsesCustomStencil)
				{
					CustomDepthStencilUsage.bSamplesCustomStencil |= true;
					break;
				}
			}
		}
		
		FHighResScreenshotConfig& Config = GetHighResScreenshotConfig();

		// If the highres screenshot UI is open and we're not taking a highres screenshot this frame
		if (
	#if WITH_EDITOR
			Config.bDisplayCaptureRegion ||
	#endif	
			GIsHighResScreenshot)
		{
			CustomDepthStencilUsage.bUsesCustomDepthStencil |= Config.bMaskEnabled;
			CustomDepthStencilUsage.bSamplesCustomStencil |= Config.bMaskEnabled;
		}
	}

	return CustomDepthStencilUsage;
}

static void RenderOpaqueFX(
	FRDGBuilder& GraphBuilder,
	FSceneRenderer& SceneRenderer,
	TConstStridedView<FSceneView> Views,
	FSceneUniformBuffer &SceneUniformBuffer,
	FFXSystemInterface* FXSystem,
	TRDGUniformBufferRef<FSceneTextureUniformParameters> SceneTexturesUniformBuffer)
{
	// Notify the FX system that opaque primitives have been rendered and we now have a valid depth buffer.
	if (FXSystem && Views.Num() > 0)
	{
		FXSystem->PostRenderOpaque(GraphBuilder, Views, SceneUniformBuffer, true /*bAllowGPUParticleUpdate*/);
	}

	// Before the sort manager so sorts requested by extensions this frame are processed.
	SceneRenderer.GetSceneExtensionsRenderers().PostRenderOpaque(GraphBuilder);

	for (FGPUSortManager* GPUSortManager : FGPUSortManagerSceneExtension::GetManagers(SceneRenderer.Scene, FXSystem))
	{
		GPUSortManager->OnPostRenderOpaque(GraphBuilder);
	}
}

static void BuildMeshRenderingCommands(FRDGBuilder& GraphBuilder, EMeshPass::Type MeshPass, FViewInfo& View, const FGPUScene& GPUScene, FInstanceCullingManager& InstanceCullingManager, FInstanceCullingDrawParams& OutParams)
{
	if (auto* Pass = View.ParallelMeshDrawCommandPasses[MeshPass])
	{
		Pass->BuildRenderingCommands(GraphBuilder, GPUScene, OutParams);

		// When batching is disabled instead of a single UniformBuffer we get a separate buffers for each mesh pass
		// Because mobile renderer manually merges several mesh passes into a single RDG pass we can't specify InstanceCullingDrawParams for each mesh pass through RDG pass parameters (only one)
		// We do these dummy RDG passes to make sure InstanceCullingDrawParams are initialized for each mesh pass
		if (!FInstanceCullingManager::AllowBatchedBuildRenderingCommands(GPUScene))
		{
			GraphBuilder.AddPass(
				RDG_EVENT_NAME("SetupInstanceCullingDrawParams"),
				&OutParams,
				ERDGPassFlags::Raster | ERDGPassFlags::SkipRenderPass | ERDGPassFlags::NeverCull, [](FRDGAsyncTask, FRHICommandList&){});
		}
	}
	else
	{
		InstanceCullingManager.SetDummyCullingParams(GraphBuilder, OutParams);
	}
}

BEGIN_SHADER_PARAMETER_STRUCT(FMobileRenderPassParameters,)
	SHADER_PARAMETER_STRUCT_INCLUDE(FViewShaderParameters, View)
	SHADER_PARAMETER_STRUCT_INCLUDE(FInstanceCullingDrawParams, InstanceCullingDrawParams)
	SHADER_PARAMETER_RDG_UNIFORM_BUFFER(FMobileBasePassUniformParameters, MobileBasePass)
	SHADER_PARAMETER_RDG_UNIFORM_BUFFER(FMobileFogUniformParameters, MobileFog)
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, OcclusionFeedback)
	SHADER_PARAMETER_RDG_UNIFORM_BUFFER(FLocalFogVolumeUniformParameters, LocalFogVolume)
	RDG_BUFFER_ACCESS(LocalFogVolumeTileDrawIndirectBuffer, ERHIAccess::IndirectArgs)
	SHADER_PARAMETER_RDG_TEXTURE_SRV(Texture2DArray<uint>, LocalFogVolumeTileDataTexture)
	SHADER_PARAMETER_RDG_BUFFER_SRV(Buffer<uint>, LocalFogVolumeTileDataBuffer)
	SHADER_PARAMETER_RDG_TEXTURE_SRV(Texture2D<float4>, HalfResLocalFogVolumeViewSRV)
	SHADER_PARAMETER_RDG_TEXTURE_SRV(Texture2D<float>, HalfResLocalFogVolumeDepthSRV)
	SHADER_PARAMETER_RDG_TEXTURE(Texture2D, BentNormalAOTexture)
	SHADER_PARAMETER_RDG_UNIFORM_BUFFER(LightFunctionAtlas::FLightFunctionAtlasGlobalParameters, LightFunctionAtlas)
	RDG_TEXTURE_ACCESS(ColorGradingLUT, ERHIAccess::SRVGraphics)
	RENDER_TARGET_BINDING_SLOTS()
END_SHADER_PARAMETER_STRUCT()

BEGIN_SHADER_PARAMETER_STRUCT(FMobileDeferredBasePassParameters,)
	SHADER_PARAMETER_STRUCT_INCLUDE(FViewShaderParameters, View)
	SHADER_PARAMETER_STRUCT_INCLUDE(FInstanceCullingDrawParams, InstanceCullingDrawParams)
	SHADER_PARAMETER_RDG_UNIFORM_BUFFER(FMobileBasePassUniformParameters, MobileBasePass)
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, OcclusionFeedback)
	RENDER_TARGET_BINDING_SLOTS()
END_SHADER_PARAMETER_STRUCT()

BEGIN_SHADER_PARAMETER_STRUCT(FMobileOcclusionPassParameters,)
	SHADER_PARAMETER_STRUCT_INCLUDE(FViewShaderParameters, View)
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, OcclusionFeedback)
	RENDER_TARGET_BINDING_SLOTS()
END_SHADER_PARAMETER_STRUCT()

BEGIN_SHADER_PARAMETER_STRUCT(FMobileDeferredLightingPassParameters,)
	SHADER_PARAMETER_STRUCT_INCLUDE(FViewShaderParameters, View)
	SHADER_PARAMETER_RDG_UNIFORM_BUFFER(FSceneUniformParameters, Scene)
	SHADER_PARAMETER_RDG_UNIFORM_BUFFER(FMobileBasePassUniformParameters, MobileBasePass)
	SHADER_PARAMETER_RDG_TEXTURE(Texture2D, BentNormalAOTexture)
	SHADER_PARAMETER_RDG_UNIFORM_BUFFER(LightFunctionAtlas::FLightFunctionAtlasGlobalParameters, LightFunctionAtlas)
	RDG_TEXTURE_ACCESS(LumenDiffuseIndirect, ERHIAccess::SRVGraphics)
	RDG_TEXTURE_ACCESS(LumenRoughSpecularIndirect, ERHIAccess::SRVGraphics)
	RENDER_TARGET_BINDING_SLOTS()
END_SHADER_PARAMETER_STRUCT()

BEGIN_SHADER_PARAMETER_STRUCT(FMobileDeferredFogPassParameters,)
	SHADER_PARAMETER_STRUCT_INCLUDE(FViewShaderParameters, View)
	SHADER_PARAMETER_RDG_UNIFORM_BUFFER(FSceneUniformParameters, Scene)
	SHADER_PARAMETER_RDG_UNIFORM_BUFFER(FMobileFogUniformParameters, MobileFog)
	SHADER_PARAMETER_RDG_UNIFORM_BUFFER(FLocalFogVolumeUniformParameters, LocalFogVolume)
	RDG_BUFFER_ACCESS(LocalFogVolumeTileDrawIndirectBuffer, ERHIAccess::IndirectArgs)
	SHADER_PARAMETER_RDG_TEXTURE_SRV(Texture2DArray<uint>, LocalFogVolumeTileDataTexture)
	SHADER_PARAMETER_RDG_BUFFER_SRV(Buffer<uint>, LocalFogVolumeTileDataBuffer)
	SHADER_PARAMETER_RDG_TEXTURE_SRV(Texture2D<float4>, HalfResLocalFogVolumeViewSRV)
	SHADER_PARAMETER_RDG_TEXTURE_SRV(Texture2D<float>, HalfResLocalFogVolumeDepthSRV)
	RENDER_TARGET_BINDING_SLOTS()
END_SHADER_PARAMETER_STRUCT()

BEGIN_SHADER_PARAMETER_STRUCT(FMobileDeferredTranslucentPassParameters,)
	SHADER_PARAMETER_STRUCT_INCLUDE(FViewShaderParameters, View)
	SHADER_PARAMETER_STRUCT_INCLUDE(FInstanceCullingDrawParams, InstanceCullingDrawParams)
	SHADER_PARAMETER_RDG_UNIFORM_BUFFER(FMobileBasePassUniformParameters, MobileBasePass)
	RENDER_TARGET_BINDING_SLOTS()
END_SHADER_PARAMETER_STRUCT()

BEGIN_SHADER_PARAMETER_STRUCT(FMobileDebugViewPassParameters,)
	SHADER_PARAMETER_STRUCT_INCLUDE(FViewShaderParameters, View)
	SHADER_PARAMETER_STRUCT_INCLUDE(FInstanceCullingDrawParams, InstanceCullingDrawParams)
	SHADER_PARAMETER_RDG_UNIFORM_BUFFER(FDebugViewModePassUniformParameters, DebugViewMode)
	RENDER_TARGET_BINDING_SLOTS()
END_SHADER_PARAMETER_STRUCT()

struct FMobileDebugViewPassInputs
{
	FViewShaderParameters View;
	FRDGTextureRef SceneColor = nullptr;
	FRDGTextureRef SceneColorResolve = nullptr;
	uint8 MultiViewCount = 0;
};

static FMobileDebugViewPassInputs MakeMobileDebugViewPassInputs(const FViewShaderParameters& View, const FRenderTargetBindingSlots& RenderTargets)
{
	FMobileDebugViewPassInputs Inputs;
	Inputs.View = View;
	Inputs.SceneColor = RenderTargets[0].GetTexture();
	Inputs.SceneColorResolve = RenderTargets[0].GetResolveTexture();
	Inputs.MultiViewCount = RenderTargets.MultiViewCount;
	return Inputs;
}

struct FMobileDeferredPassSetup
{
	FViewShaderParameters View;
	TRDGUniformBufferBinding<FSceneUniformParameters> Scene;
	TRDGUniformBufferBinding<FMobileBasePassUniformParameters> MobileBasePass;
	TRDGUniformBufferRef<LightFunctionAtlas::FLightFunctionAtlasGlobalParameters> LightFunctionAtlas;
	FRDGTextureRef BentNormalAOTexture = nullptr;
	FMobileLumenGI LumenGI;
	FRenderTargetBindingSlots RenderTargets;
	const FMobileBasePassUniformParameters* BasePassUniformParameters = nullptr;
	FInstanceCullingDrawParams TranslucencyInstanceCullingDrawParams;
	EMobileSSRQuality MobileSSRQuality = EMobileSSRQuality::Disabled;
};

static FRenderTargetBindingSlots MakeMobileDeferredShadingRenderTargets(const FRenderTargetBindingSlots& BasePassRenderTargets)
{
	FRenderTargetBindingSlots RenderTargets;
	RenderTargets[0] = BasePassRenderTargets[0];
	// Keep identical depth/stencil access across lighting, fog and translucency for RDG merging.
	RenderTargets.DepthStencil = BasePassRenderTargets.DepthStencil;
	RenderTargets.MultiViewCount = BasePassRenderTargets.MultiViewCount;
	return RenderTargets;
}

static bool PostProcessUsesSceneDepth(const FViewInfo& View)
{
	if ((View.FinalPostProcessSettings.DepthOfFieldScale > 0.0f && View.Family->EngineShowFlags.As<FPostProcessShowFlags>().DepthOfField)
		|| View.MobileLightShaft.IsSet())
	{
		return true;
	}
	
	// Find out whether post-process materials use CustomDepth/Stencil lookups
	for (const FPostProcessMaterialRenderInput& PostProcessMaterial : View.GetPostProcessRenderInputs().Materials)
	{
		const FMaterialRenderProxy* Proxy = PostProcessMaterial.MaterialProxy;
		check(Proxy);

		const FMaterial& Material = Proxy->GetIncompleteMaterialWithFallback(View.GetFeatureLevel());
		const FMaterialShaderMap* MaterialShaderMap = Material.GetRenderingThreadShaderMap();
		if (MaterialShaderMap->UsesSceneTexture(PPI_SceneDepth))
		{
			return true;
		}
	}

	if (IsSceneTextureReadByPostProcessMaterialEndpoints(View, PPI_SceneDepth))
	{
		return true;
	}
	
	return View.bIsSceneCapture;
}

struct FRenderViewContext
{
	FViewInfo* ViewInfo;
	int32 ViewIndex;
	bool bIsFirstView;
	bool bIsLastView;
};
using FRenderViewContextArray = TArray<FRenderViewContext, TInlineAllocator<2, SceneRenderingAllocator>>;

struct FMobileDeferredBasePassInputs
{
	FRenderViewContext ViewContext;
	FRenderTargetBindingSlots RenderTargets;
	FMobileBasePassTextures BasePassTextures;
	int32 NumColorTargets = 0;
	FViewOcclusionQueries* ViewOcclusionQueries = nullptr;
};

static void GetRenderViews(TArrayView<FViewInfo> InViews, FRenderViewContextArray& RenderViews)
{
	for (int32 ViewIndex = 0; ViewIndex < InViews.Num(); ViewIndex++)
	{
		FViewInfo& View = InViews[ViewIndex];
		if (View.ShouldRenderView())
		{
			FRenderViewContext RenderView;
			RenderView.ViewInfo = &View;
			RenderView.ViewIndex = ViewIndex;
			RenderView.bIsFirstView = (RenderViews.Num() == 0);
			RenderView.bIsLastView = false;

			RenderViews.Add(RenderView);
		}
	}

	if (RenderViews.Num())
	{
		RenderViews.Last().bIsLastView = true;
	}
}

static bool IsShadowOnlyTimeslice_RT(const FSceneViewFamily* InViewFamily, FScene* Scene)
{
	check(IsInParallelRenderingThread());
	if (!InViewFamily->Views.Num())
	{
		return false;
	}
	return InViewFamily->Views[0]->IsRuntimeReflectionCapture() && Scene->GetExtension<FReflectionEnvironmentSceneExtension>().ReflectionSceneData.RuntimeCaptureTimesliceFaceCount_RT == 0;
}

FMobileSceneRenderer::FMobileSceneRenderer(const FViewFamilyRenderInputs& Inputs)
	: FSceneRenderer(Inputs)
	, bGammaSpace(!IsMobileHDR())
	, bDeferredShading(IsMobileDeferredShadingEnabled(ShaderPlatform))
	, bRequiresDBufferDecals(IsUsingDBuffers(ShaderPlatform))
	, bUseVirtualTexturing(UseVirtualTexturing(ShaderPlatform) && GetRendererOutput() != FSceneRenderer::ERendererOutput::DepthPrepassOnly && !IsShadowOnlyTimeslice_RT(&ViewFamily, Scene))
	, bSupportsSimpleLights(bDeferredShading || MobileForwardEnableParticleLights(ShaderPlatform))
{
	bRenderToSceneColor = false;
	bModulatedShadowsInUse = false;
	bShouldRenderCustomDepth = false;
	bIsFullDepthPrepassEnabled = (Scene->GetEarlyZPassMode() == DDM_AllOpaque || Scene->GetEarlyZPassMode() == DDM_AllOpaqueNoVelocity);
	bIsMaskedOnlyDepthPrepassEnabled = Scene->GetEarlyZPassMode() == DDM_MaskedOnly;
	bEnableClusteredLocalLights = MobileForwardEnableLocalLights(ShaderPlatform);
	bEnableClusteredReflections = MobileForwardEnableClusteredReflections(ShaderPlatform);
		
	StandardTranslucencyPass = ViewFamily.AllowTranslucencyAfterDOF() ? ETranslucencyPass::TPT_TranslucencyStandard : ETranslucencyPass::TPT_AllTranslucency;
	StandardTranslucencyMeshPass = TranslucencyPassToMeshPass(StandardTranslucencyPass);

	// Don't do occlusion queries when doing scene captures
	for (FViewInfo& View : Views)
	{
		if (View.bIsSceneCapture)
		{
			View.bDisableQuerySubmissions = true;
			View.bIgnoreExistingQueries = true;
		}
	}

	NumMSAASamples = GetDefaultMSAACount(ERHIFeatureLevel::ES3_1);
	// As of UE 5.4 only vulkan supports inline (single pass) tonemap
	bTonemapSubpass = IsMobileTonemapSubpassEnabled(ShaderPlatform, ViewFamily.bRequireMultiView) && ViewFamily.bResolveScene && GetRendererOutput() != FSceneRenderer::ERendererOutput::DepthPrepassOnly;
	bTonemapSubpassInline = IsMobileTonemapSubpassEnabledInline(ShaderPlatform, ViewFamily.bRequireMultiView, NumMSAASamples) && bTonemapSubpass;
	bRequiresSceneDepthAux = MobileRequiresSceneDepthAux(ShaderPlatform) && !bTonemapSubpass;

	// Lumen GI reads the GBuffer from compute, so it needs deferred multipass where the GBuffer is stored.
	const bool bLumenGIForFamily = DoesPlatformSupportLumenGI(ShaderPlatform)
		&& bDeferredShading
		&& RequiresMultiPass(NumMSAASamples, ShaderPlatform)
		&& GetRendererOutput() == FSceneRenderer::ERendererOutput::FinalSceneColor
		&& !IsShadowOnlyTimeslice_RT(&ViewFamily, Scene);
	TBitArray<> LumenGIViews(false, AllViews.Num());
	for (const FViewInfo& View : Views)
	{
		LumenGIViews[View.SceneRendererPrimaryViewId] = bLumenGIForFamily && ShouldRenderLumenDiffuseGI(Scene, View);
	}
	// The mobile renderer decides AO, reflections and HZB in its own passes, so only the diffuse indirect method is set; the rest stay disabled.
	ViewPipelineStates.SetNum(AllViews.Num());
	for (const FViewInfo* View : AllViews)
	{
		TPipelineState<FPerViewPipelineState>& ViewPipelineState = GetViewPipelineStateWritable(*View);
		ViewPipelineState.Set(&FPerViewPipelineState::DiffuseIndirectMethod, LumenGIViews[View->SceneRendererPrimaryViewId] ? EDiffuseIndirectMethod::Lumen : EDiffuseIndirectMethod::Disabled);
		ViewPipelineState.Commit();
	}

	// Initialize scene renderer extensions here, after the rest of the renderer has been initialized
	InitSceneExtensionsRenderers(ViewFamily.EngineShowFlags, true);
}

class FMobileDirLightShaderParamsRenderResource : public FRenderResource
{
public:
	using MobileDirLightUniformBufferRef = TUniformBufferRef<FMobileDirectionalLightShaderParameters>;

	virtual void InitRHI(FRHICommandListBase& RHICmdList) override
	{
		UniformBufferRHI =
			MobileDirLightUniformBufferRef::CreateUniformBufferImmediate(
				FMobileDirectionalLightShaderParameters(),
				UniformBuffer_MultiFrame);
	}

	virtual void ReleaseRHI() override
	{
		UniformBufferRHI.SafeRelease();
	}

	MobileDirLightUniformBufferRef UniformBufferRHI;
};

TUniformBufferRef<FMobileDirectionalLightShaderParameters>& GetNullMobileDirectionalLightShaderParameters()
{
	static TGlobalResource<FMobileDirLightShaderParamsRenderResource>* NullLightParams;
	if (!NullLightParams)
	{
		NullLightParams = new TGlobalResource<FMobileDirLightShaderParamsRenderResource>();
	}
	check(!!NullLightParams->UniformBufferRHI);
	return NullLightParams->UniformBufferRHI;
}

void FMobileSceneRenderer::PrepareViewVisibilityLists()
{
	// Prepare view's visibility lists.
	// TODO: only do this when CSM + static is required.
	for (auto& View : Views)
	{
		FMobileCSMVisibilityInfo& MobileCSMVisibilityInfo = View.MobileCSMVisibilityInfo;
		// Init list of primitives that can receive Dynamic CSM.
		MobileCSMVisibilityInfo.MobilePrimitiveCSMReceiverVisibilityMap.Init(false, View.PrimitiveVisibilityMap.Num());

		// Init static mesh visibility info for CSM drawlist
		MobileCSMVisibilityInfo.MobileCSMStaticMeshVisibilityMap.Init(false, View.StaticMeshVisibilityMap.Num());

		// Init static mesh visibility info for default drawlist that excludes meshes in CSM only drawlist.
		MobileCSMVisibilityInfo.MobileNonCSMStaticMeshVisibilityMap = View.StaticMeshVisibilityMap;
	}
}

void FMobileSceneRenderer::SetupMobileBasePassAfterShadowInit(FExclusiveDepthStencil::Type BasePassDepthStencilAccess, TArrayView<FViewCommands> ViewCommandsPerView, FInstanceCullingManager& InstanceCullingManager)
{
	// Sort front to back on all platforms, even HSR benefits from it
	//const bool bWantsFrontToBackSorting = (GHardwareHiddenSurfaceRemoval == false);

	// compute keys for front to back sorting and dispatch pass setup.
	for (int32 ViewIndex = 0; ViewIndex < AllViews.Num(); ++ViewIndex)
	{
		FViewInfo& View = *AllViews[ViewIndex];
		FViewCommands& ViewCommands = ViewCommandsPerView[ViewIndex];

		if (ViewCommands.MeshCommands[EMeshPass::BasePass].IsEmpty() && ViewCommands.MeshCommands[EMeshPass::MobileBasePassCSM].IsEmpty() && View.NumVisibleDynamicMeshElements[EMeshPass::BasePass] == 0 && ViewCommands.NumDynamicMeshCommandBuildRequestElements[EMeshPass::BasePass] == 0)
		{
			continue;
		}

		FMeshPassProcessor* MeshPassProcessor = FPassProcessorManager::CreateMeshPassProcessor(EShadingPath::Mobile, EMeshPass::BasePass, Scene->GetFeatureLevel(), Scene, &View, nullptr);

		FMeshPassProcessor* BasePassCSMMeshPassProcessor = FPassProcessorManager::CreateMeshPassProcessor(EShadingPath::Mobile, EMeshPass::MobileBasePassCSM, Scene->GetFeatureLevel(), Scene, &View, nullptr);

		TArray<int32, TInlineAllocator<2> > ViewIds;
		ViewIds.Add(View.SceneRendererPrimaryViewId);
		// Only apply instancing for ISR to main view passes
		EInstanceCullingMode InstanceCullingMode = View.IsInstancedStereo() ? EInstanceCullingMode::Stereo : EInstanceCullingMode::Normal;
		if (InstanceCullingMode == EInstanceCullingMode::Stereo)
		{
			check(View.GetInstancedView() != nullptr);
			ViewIds.Add(View.GetInstancedView()->SceneRendererPrimaryViewId);
		}

		// Run sorting on BasePass, as it's ignored inside FSceneRenderer::SetupMeshPass, so it can be done after shadow init on mobile.
		FParallelMeshDrawCommandPass& Pass = *View.CreateMeshPass(EMeshPass::BasePass);
		if (ShouldDumpMeshDrawCommandInstancingStats())
		{
			Pass.SetDumpInstancingStats(GetMeshPassName(EMeshPass::BasePass));
		}

		FSceneCullingRenderer* SceneCullingRenderer = GetSceneExtensionRendererPtr<FSceneCullingRenderer>();
		FSceneCullingRendererHierarchicalCullingQuery* HierarchicalCullingQuery = SceneCullingRenderer ? SceneCullingRenderer->GetPrimaryViewHierarchicalCullingQuery(View.SceneRendererPrimaryViewId) : nullptr;
		Pass.DispatchPassSetup(
			Scene,
			View,
			View.DynamicPrimitiveCollector,
			FInstanceCullingContext(GetMeshPassName(EMeshPass::BasePass), ShaderPlatform, &InstanceCullingManager, ViewIds, View.PrevViewInfo.HZB, InstanceCullingMode, EInstanceCullingFlags::None, EBatchProcessingMode::UnCulled, HierarchicalCullingQuery),
			EMeshPass::BasePass,
			BasePassDepthStencilAccess,
			MeshPassProcessor,
			View.DynamicMeshElements,
			&View.DynamicMeshElementsPassRelevance,
			View.NumVisibleDynamicMeshElements[EMeshPass::BasePass],
			ViewCommands.DynamicMeshCommandBuildRequests[EMeshPass::BasePass],
			ViewCommands.DynamicMeshCommandBuildFlags[EMeshPass::BasePass],
			ViewCommands.NumDynamicMeshCommandBuildRequestElements[EMeshPass::BasePass],
			ViewCommands.MeshCommands[EMeshPass::BasePass],
			BasePassCSMMeshPassProcessor,
			&ViewCommands.MeshCommands[EMeshPass::MobileBasePassCSM]);
	}
}

/**
 * Initialize scene's views.
 * Check visibility, sort translucent items, etc.
 */
void FMobileSceneRenderer::InitViews(
	FRDGBuilder& GraphBuilder,
	FSceneTexturesConfig& SceneTexturesConfig,
	FInstanceCullingManager& InstanceCullingManager,
	FVirtualTextureUpdater* VirtualTextureUpdater,
	FInitViewTaskDatas& TaskDatas)
{
	FRHICommandListImmediate& RHICmdList = GraphBuilder.RHICmdList;
	const FReflectionEnvironmentSceneExtension& ReflectionExtension = Scene->GetExtension<FReflectionEnvironmentSceneExtension>();
	FReflectionEnvironmentSceneExtension::FRenderer& ReflectionRenderer = GetSceneExtensionRenderer<FReflectionEnvironmentSceneExtension::FRenderer>();
	const FDistanceFieldSceneExtension& DistanceFieldExtension = Scene->GetExtension<FDistanceFieldSceneExtension>();
	
	SCOPED_DRAW_EVENT(RHICmdList, InitViews);

	SCOPE_CYCLE_COUNTER(STAT_InitViewsTime);
	RDG_CSV_STAT_EXCLUSIVE_SCOPE(GraphBuilder, InitViews_Scene);

	check(Scene);

	const bool bShadowOnlyTimeslice = IsShadowOnlyTimeslice_RT(&ViewFamily, Scene);
	const bool bRendererOutputFinalSceneColor = (GetRendererOutput() != ERendererOutput::DepthPrepassOnly) && !bShadowOnlyTimeslice;

	PreVisibilityFrameSetup(GraphBuilder);

	if (Scene->InstanceCullingOcclusionQueryRenderer
		&& Scene->InstanceCullingOcclusionQueryRenderer->InstanceOcclusionQueryBuffer)
	{
		InstanceCullingManager.InstanceOcclusionQueryBuffer = GraphBuilder.RegisterExternalBuffer(Scene->InstanceCullingOcclusionQueryRenderer->InstanceOcclusionQueryBuffer);
		InstanceCullingManager.InstanceOcclusionQueryBufferFormat = Scene->InstanceCullingOcclusionQueryRenderer->InstanceOcclusionQueryBufferFormat;
	}

	FILCUpdatePrimTaskData* ILCTaskData = nullptr;
	FIndirectLightingSceneExtension* IndirectLightingExtension = Scene->GetExtensionPtr<FIndirectLightingSceneExtension>();

	const FExclusiveDepthStencil::Type BasePassDepthStencilAccess = Scene->GetDefaultBasePassDepthStencilAccess();

	const bool bFXRequiresEarlyViewUniformBuffer = FXSystem && FXSystem->RequiresEarlyViewUniformBuffer();
	PRAGMA_DISABLE_DEPRECATION_WARNINGS
	if ((bFXRequiresEarlyViewUniformBuffer || OnEarlyViewUniformBufferCreated.IsBound()) && Views.IsValidIndex(0) && bRendererOutputFinalSceneColor)
	{
		// This is to init the ViewUniformBuffer before rendering for the Niagara compute shader.
		// This needs to run before ComputeViewVisibility() is called, but the views normally initialize the ViewUniformBuffer after that (at the end of this method).

		// during ISR, instanced view RHI resources need to be initialized first.
		if (FViewInfo* InstancedView = const_cast<FViewInfo*>(Views[0].GetInstancedView()))
		{
			InstancedView->InitRHIResources();
		}
		Views[0].InitRHIResources();
		if (bFXRequiresEarlyViewUniformBuffer)
		{
			FXSystem->PostInitViews(GraphBuilder, GetSceneViews(), !ViewFamily.EngineShowFlags.As<FEditorShowFlags>().HitProxies);
		}
		OnEarlyViewUniformBufferCreated.Broadcast(GraphBuilder);
	}
	PRAGMA_ENABLE_DEPRECATION_WARNINGS

	TaskDatas.VisibilityTaskData->ProcessRenderThreadTasks();
	TaskDatas.VisibilityTaskData->FinishGatherDynamicMeshElements(BasePassDepthStencilAccess, InstanceCullingManager, VirtualTextureUpdater);

	// Volumetric fog requires a full depth before lighting
	const bool bShouldRenderVolumetricFog = ShouldRenderVolumetricFog(Scene, ViewFamily) && (bIsFullDepthPrepassEnabled || (bDeferredShading && !MobileAllowFramebufferFetch(ShaderPlatform)));
	FHeightFogSceneRenderer& HeightFogRenderer = GetSceneExtensionRenderer<FHeightFogSceneRenderer>();
	HeightFogRenderer.SetShouldRenderMobileVolumetricFog(bShouldRenderVolumetricFog);
	if (bShouldRenderVolumetricFog && bRendererOutputFinalSceneColor)
	{
		HeightFogRenderer.SetupVolumetricFog();
	}
	PostVisibilityFrameSetup(ILCTaskData);

	FIntPoint RenderTargetSize = ViewFamily.RenderTarget->GetSizeXY();
	EPixelFormat RenderTargetPixelFormat = PF_Unknown;
	if (ViewFamily.RenderTarget->GetRenderTargetTexture().IsValid())
	{
		RenderTargetSize = ViewFamily.RenderTarget->GetRenderTargetTexture()->GetSizeXY();
		RenderTargetPixelFormat = ViewFamily.RenderTarget->GetRenderTargetTexture()->GetFormat();
	}

	// When using raw output, primary scaling renders to the upper left of a fixed size render target for percentages <100, leaving some of the render target unused.
	// The render target and accompanying view rect are then submitted to an external compositor (such as an OpenXR runtime) which will perform spatial scaling independently.
	const bool bUsingRawOutput = Views[0].PrimaryScreenPercentageMethod == EPrimaryScreenPercentageMethod::RawOutput;
	const bool bRequiresUpscale = !bUsingRawOutput && ((int32)RenderTargetSize.X > FamilySize.X || (int32)RenderTargetSize.Y > FamilySize.Y);

	// ES requires that the back buffer and depth match dimensions.
	// For the most part this is not the case when using scene captures. Thus scene captures always render to scene color target.
	const bool bShouldCompositeEditorPrimitives = FSceneRenderer::ShouldCompositeEditorPrimitives(Views[0]);
	const bool bShouldRenderHMDDistortion = ViewFamily.EngineShowFlags.As<FPostProcessShowFlags>().StereoRendering && ViewFamily.EngineShowFlags.As<FPostProcessShowFlags>().HMDDistortion;
	bRenderToSceneColor = !bGammaSpace 
						|| bShouldRenderHMDDistortion 
						|| bRequiresUpscale 
						|| bShouldCompositeEditorPrimitives 
						|| Views[0].bIsSceneCapture 
						|| Views[0].bIsReflectionCapture 
						|| (NumMSAASamples > 1 && (RenderTargetPixelFormat != PF_Unknown && RenderTargetPixelFormat != SceneTexturesConfig.ColorFormat))
						|| bIsFullDepthPrepassEnabled;

	bool bSceneDepthCapture = (
		ViewFamily.SceneCaptureSource == SCS_SceneColorSceneDepth ||
		ViewFamily.SceneCaptureSource == SCS_SceneDepth ||
		ViewFamily.SceneCaptureSource == SCS_DeviceDepth);
	// Check if any of the custom render passes outputs depth texture, used to decide whether to enable bPreciseDepthAux.
	for (FViewInfo* View : AllViews)
	{
		if (View->CustomRenderPass)
		{
			ESceneCaptureSource CaptureSource = View->CustomRenderPass->GetSceneCaptureSource();
			if (CaptureSource == SCS_SceneColorSceneDepth ||
				CaptureSource == SCS_SceneDepth ||
				CaptureSource == SCS_DeviceDepth)
			{
				bSceneDepthCapture = true;
				break;
			}
		}
	}

	const FPlanarReflectionSceneProxy* PlanarReflectionSceneProxy = ReflectionExtension.GetForwardPassGlobalPlanarReflection();

	bShouldRenderVelocities = ShouldRenderVelocities();

	const bool bUsesShadowMask = UsesShadowMask(ShaderPlatform, FeatureLevel, Scene);

	// Runtime reflection captures should support shadows.  Offline reflection captures do not.
	const bool bRequiresShadowProjections = bUsesShadowMask
		&& ViewFamily.EngineShowFlags.As<FLightingShowFlags>().Lighting
		&& (!Views[0].bIsReflectionCapture || Views[0].IsRuntimeReflectionCapture())
		&& !Views[0].bIsPlanarReflection
		&& !ViewFamily.EngineShowFlags.As<FEditorShowFlags>().HitProxies
		&& !ViewFamily.EngineShowFlags.As<FVisualizeShowFlags>().VisualizeLightCulling
		&& !ViewFamily.UseDebugViewPS()
		&& (bRendererOutputFinalSceneColor || bShadowOnlyTimeslice);

	// No HZB when only rendering a depth prepass. Building it samples scene depth after the main pass (bKeepDepthContent below).
	FMobileHZBDepthDecision HZBDepthDecision;
	HZBDepthDecision.Requesters = bRendererOutputFinalSceneColor ? GetHZBRequesters(Views) : EMobileHZBRequesters::None;

	InitAmbientOcclusionSettings();

	// Wait for visibilityTaskData to finish as IsMobileSeparateTranslucencyActive depends on results from SetupMeshPasses.
	TaskDatas.VisibilityTaskData->Finish();
	
	bool bUsingOcclusionFeedback = Views[0].ViewState && Views[0].ViewState->OcclusionFeedback.IsInitialized();
	bAdrenoOcclusionMode = (DoOcclusionQueries(ViewFamily) && !bUsingOcclusionFeedback && !Views[0].bDisableQuerySubmissions && CVarMobileAdrenoOcclusionMode.GetValueOnAnyThread() != 0);

	// Whether we need to store depth for post-processing
	// On PowerVR we see flickering of shadows and depths not updating correctly if targets are discarded.
	const bool bForceDepthResolve = (CVarMobileForceDepthResolve.GetValueOnRenderThread() == 1);
	const bool bSeparateTranslucencyActive = IsMobileSeparateTranslucencyActive(Views.GetData(), Views.Num()); 
	// Endpoint requests are per view, so any view's can need the depth.
	const bool bPostProcessUsesSceneDepth = PostProcessUsesSceneDepth(Views[0])
		|| Algo::AnyOf(Views, [](const FViewInfo& View) { return IsSceneTextureReadByPostProcessMaterialEndpoints(View, PPI_SceneDepth); });
	const bool bRequireSeparateViewPass = Views.Num() > 1 && !Views[0].bIsMobileMultiViewEnabled;
	const bool bRequiresMultiPass = RequiresMultiPass(NumMSAASamples, ShaderPlatform);
	const bool bVisualizeCSMOverlay = Views.Num() > 0 && UE::Renderer::CSMOverlay::HasEndpointRequest(Views[0]);
	bool bDistortionRequiresSceneDepth = false;
	if (!bTonemapSubpass)
	{
		for (const FViewInfo& View : Views)
		{
			const bool bDistortionPassRuns = IsMobileDistortionBeforeTranslucency(ShaderPlatform) || IsPostProcessingEnabled(View);
			bDistortionRequiresSceneDepth |= bDistortionPassRuns && ShouldRenderMobileDistortion(View);
		}
	}

	bool bKeepDepthContent =
		bRequiresMultiPass ||
		bForceDepthResolve ||
		bSeparateTranslucencyActive ||
		Views[0].bIsReflectionCapture ||
		bDistortionRequiresSceneDepth ||
		(bDeferredShading && bPostProcessUsesSceneDepth) ||
		(bDeferredShading && bSceneDepthCapture) ||
		IsTemporalAccumulationBasedMethod(Views[0].AntiAliasingMethod) ||
		bRequireSeparateViewPass ||
		bIsFullDepthPrepassEnabled ||
		HZBDepthDecision.RequiresStoredDepth() ||
		(bAdrenoOcclusionMode && IsVulkanPlatform(ShaderPlatform)) ||
		GraphBuilder.IsDumpingFrame() ||
		bVisualizeCSMOverlay;

	// never keep MSAA depth if SceneDepthAux is enabled
	bKeepDepthContent = ((NumMSAASamples > 1) && bRequiresSceneDepthAux) ? false : bKeepDepthContent;

	GetSceneExtensionRenderer<FDistanceFieldSceneRenderer>().InitMobileDistanceFieldAO(AnyViewHasGIMethodSupportingDFAO());
	const bool bEnableDistanceFieldAO = GetSceneExtensionRenderer<FDistanceFieldSceneRenderer>().ShouldRenderMobileDistanceFieldAO();
	
	// Depth is needed for Editor Primitives
	if (bShouldCompositeEditorPrimitives)
	{
		bKeepDepthContent = true;
	}

	// Depth is needed for the DebugView mesh pass, which runs after the main pass and tests against its depth.
	if (HasDebugViewPass(ViewFamily))
	{
		bKeepDepthContent = true;
	}

	// In the editor RHIs may split a render-pass into several cmd buffer submissions, so all targets need to Store
	if (IsSimulatedPlatform(ShaderPlatform))
	{
		bKeepDepthContent = true;
	}
	// Update the bKeepDepthContent based on the mobile renderer status.
	SceneTexturesConfig.bKeepDepthContent = bKeepDepthContent;
	// If we render in a single pass MSAA targets can be memoryless. The DebugView mesh pass copies the resolved depth after the main pass,
	// and memoryless depth isn't resolved without depth-stencil resolve support.
    SceneTexturesConfig.bMemorylessMSAA = !(bRequiresMultiPass || bShouldCompositeEditorPrimitives || bRequireSeparateViewPass || HasDebugViewPass(ViewFamily));
    SceneTexturesConfig.NumSamples = NumMSAASamples;
	SceneTexturesConfig.ExtraSceneColorCreateFlags |= (bTonemapSubpassInline ? TexCreate_InputAttachmentRead : TexCreate_None);
    SceneTexturesConfig.BuildSceneColorAndDepthFlags();
	// Endpoint materials read the GBuffer in post processing, where memoryless (tile-local) GBuffer textures can't be bound. Pixel local
	// storage never writes the GBuffer textures, so the endpoints fail those requests instead.
	const bool bEndpointsReadGBuffer = bDeferredShading && !UsingPixelLocalStorage(ShaderPlatform) && Algo::AnyOf(Views, [](const FViewInfo& View) { return IsGBufferReadByPostProcessMaterialEndpoints(View); });
	const bool bStoreGBuffer = ShouldStoreMobileGBuffer(bDeferredShading, bRequiresMultiPass, GraphBuilder.IsDumpingFrame(), bRequireSeparateViewPass) || bEndpointsReadGBuffer;
	if (bDeferredShading) 
	{
		SceneTexturesConfig.SetupMobileGBufferFlags(bStoreGBuffer);
	}

	SceneTexturesConfig.bRequiresDepthAux = bRequiresSceneDepthAux;
	// When we capturing scene depth, use a more precise format for SceneDepthAux as it will be used as a source DepthTexture
	if (bSceneDepthCapture)
	{
		SceneTexturesConfig.bPreciseDepthAux = true;
	}

	// Commit the frame configuration once, in declaration order; later code reads FrameConfiguration.
	FrameConfiguration.Set(&FMobileFrameConfiguration::bDeferredShading, bDeferredShading);
	FrameConfiguration.Set(&FMobileFrameConfiguration::bIsFullDepthPrepassEnabled, bIsFullDepthPrepassEnabled);
	FrameConfiguration.Set(&FMobileFrameConfiguration::bRequiresSceneDepthAux, bRequiresSceneDepthAux);
	FrameConfiguration.Set(&FMobileFrameConfiguration::bTonemapSubpass, bTonemapSubpass);
	FrameConfiguration.Set(&FMobileFrameConfiguration::bUsesShadowMask, bUsesShadowMask);
	FrameConfiguration.Set(&FMobileFrameConfiguration::bRequiresShadowProjections, bRequiresShadowProjections);
	FrameConfiguration.Set(&FMobileFrameConfiguration::HZBDepthDecision, HZBDepthDecision);
	FrameConfiguration.Set(&FMobileFrameConfiguration::bMobileSSAO, bRendererOutputFinalSceneColor && !ViewSSAOSettings.IsEmpty());
	FrameConfiguration.Set(&FMobileFrameConfiguration::bMobileSSR, EnumHasAnyFlags(HZBDepthDecision.Requesters, EMobileHZBRequesters::ScreenSpaceReflections));
	FrameConfiguration.Set(&FMobileFrameConfiguration::bRequiresMultiPass, bRequiresMultiPass);
	FrameConfiguration.Set(&FMobileFrameConfiguration::bKeepDepthContent, bKeepDepthContent);
	FrameConfiguration.Set(&FMobileFrameConfiguration::bEnableDistanceFieldAO, bEnableDistanceFieldAO);
	FrameConfiguration.Set(&FMobileFrameConfiguration::bStoreGBuffer, bStoreGBuffer);
	FrameConfiguration.Set(&FMobileFrameConfiguration::GBufferStorage, GetMobileGBufferStorage(bDeferredShading, bStoreGBuffer));
	FrameConfiguration.Set(&FMobileFrameConfiguration::bAmbientOcclusionBeforeMainPass, ShouldRenderMobileAmbientOcclusionBeforeMainPass(bIsFullDepthPrepassEnabled, bDeferredShading, bRequiresMultiPass, !ViewSSAOSettings.IsEmpty() && MobileAmbientOcclusionUsesCompute()));
	FrameConfiguration.Commit();
	
	// Find out whether custom depth pass should be rendered.
	{
		bool bCouldUseCustomDepthStencil = (!Scene->World || (Scene->World->WorldType != EWorldType::Inactive));
		FMobileCustomDepthStencilUsage CustomDepthStencilUsage;
		for (int32 ViewIndex = 0; ViewIndex < Views.Num(); ViewIndex++)
		{
			CustomDepthStencilUsage = GetCustomDepthStencilUsage(Views[ViewIndex]);
			Views[ViewIndex].bCustomDepthStencilValid = bCouldUseCustomDepthStencil && CustomDepthStencilUsage.bUsesCustomDepthStencil;
			bShouldRenderCustomDepth |= Views[ViewIndex].bCustomDepthStencilValid;
			SceneTexturesConfig.bSamplesCustomStencil |= bShouldRenderCustomDepth && CustomDepthStencilUsage.bSamplesCustomStencil;
		}
	}
	
	// Finalize and set the scene textures config.
	FSceneTexturesConfig::Set(SceneTexturesConfig);

	bool bShouldRenderSkyAtmosphere = false;
	if (bRendererOutputFinalSceneColor)
	{
		// This must happen before we start initialising and using views (allocating SkyLightSceneData.SkyIrradianceEnvironmentMap).
		ReflectionRenderer.UpdateSkyIrradianceBuffer(GraphBuilder);

		// Initialise Sky/View resources before the view global uniform buffer is built.
		bShouldRenderSkyAtmosphere = ShouldRenderSkyAtmosphere(Scene, ViewFamily.EngineShowFlags);
		if (bShouldRenderSkyAtmosphere)
		{
			GetSceneExtensionRenderer<FSkyAtmosphereSceneRenderer>().InitSkyAtmosphereForViews(RHICmdList, GraphBuilder);
		}
	}
		
	FRDGExternalAccessQueue ExternalAccessQueue;

	// initialize per-view uniform buffer.  Pass in shadow info as necessary.
	for (int32 ViewIndex = Views.Num() - 1; ViewIndex >= 0; --ViewIndex)
	{
		FViewInfo& View = Views[ViewIndex];
		
		View.UpdatePreExposure();

		// Initialize the view's RHI resources.
		View.InitRHIResources();
	}

	for (int32 i = 0; i < CustomRenderPassInfos.Num(); ++i)
	{
		for (FViewInfo& View : CustomRenderPassInfos[i].Views)
		{
			View.InitRHIResources();
		}		
	}

	if (bRendererOutputFinalSceneColor || bShadowOnlyTimeslice)
	{
		const bool bDynamicShadows = ViewFamily.EngineShowFlags.As<FLightingShowFlags>().DynamicShadows;
		if (bDynamicShadows)
		{
			// Setup dynamic shadows.
			TaskDatas.DynamicShadows = InitDynamicShadows(GraphBuilder, InstanceCullingManager);
		}
		else
		{
			// TODO: only do this when CSM + static is required.
			PrepareViewVisibilityLists();
		}
	}

	if (bRendererOutputFinalSceneColor)
	{
		SetupMobileBasePassAfterShadowInit(BasePassDepthStencilAccess, TaskDatas.VisibilityTaskData->GetViewCommandsPerView(), InstanceCullingManager);

		// if we kicked off ILC update via task, wait and finalize.
		if (ILCTaskData && IndirectLightingExtension)
		{
			IndirectLightingExtension->FinalizeCacheUpdates(RHICmdList, *this, *ILCTaskData);
		}
	}

	ExternalAccessQueue.Submit(GraphBuilder);

	extern TSet<IPersistentViewUniformBufferExtension*> PersistentViewUniformBufferExtensions;

	for (IPersistentViewUniformBufferExtension* Extension : PersistentViewUniformBufferExtensions)
	{
		Extension->BeginFrame();

		for (int32 ViewIndex = 0; ViewIndex < Views.Num(); ViewIndex++)
		{
			// Must happen before RHI thread flush so any tasks we dispatch here can land in the idle gap during the flush
			Extension->PrepareView(&Views[ViewIndex]);
		}
	}

	if (bRendererOutputFinalSceneColor)
	{
		if (bDeferredShading ||
			bEnableClusteredLocalLights || 
			bEnableClusteredReflections)
		{
			ReflectionRenderer.SetupSceneReflectionCaptureBuffer();
		}
		UpdateSkyReflectionUniformBuffer(RHICmdList);

		// Now that the indirect lighting cache is updated, we can update the uniform buffers.
		if (IndirectLightingExtension)
		{
			IndirectLightingExtension->UpdatePrimitiveBuffers(RHICmdList, Views);
		}

		Scene->GetExtension<FVolumetricLightmapSceneExtension>().TrimCPUInterpolationCache();

		UpdateDirectionalLightUniformBuffers(GraphBuilder, Views[0]);
	}
}

static FRDGBufferUAVRef CreateMobileOcclusionFeedbackUAV(FRDGBuilder& GraphBuilder, const FViewInfo& View, const FViewOcclusionQueries* ViewQueries)
{
	if (ViewQueries && ViewQueries->bFlushQueries && View.GetFeatureLevel() == ERHIFeatureLevel::ES3_1 &&
		View.ViewState && View.ViewState->OcclusionFeedback.IsInitialized())
	{
		FRDGBufferRef FeedbackBuffer = View.ViewState->OcclusionFeedback.GetGPUFeedbackBuffer();
		if (FeedbackBuffer)
		{
			return GraphBuilder.CreateUAV(FeedbackBuffer);
		}
	}
	return nullptr;
}

static void BeginOcclusionScope(FRDGBuilder& GraphBuilder, TArray<FViewInfo>& Views)
{
	for (int32 ViewIndex = 0; ViewIndex < Views.Num(); ViewIndex++)
	{
		FViewInfo& View = Views[ViewIndex];
		if (View.ShouldRenderView() && View.ViewState && View.ViewState->OcclusionFeedback.IsInitialized())
		{
			View.ViewState->OcclusionFeedback.BeginOcclusionScope(GraphBuilder);
		}
	}
}

static void EndOcclusionScope(FRDGBuilder& GraphBuilder, TArray<FViewInfo>& Views)
{
	for (int32 ViewIndex = 0; ViewIndex < Views.Num(); ViewIndex++)
	{
		FViewInfo& View = Views[ViewIndex];
		if (View.ShouldRenderView() && View.ViewState && View.ViewState->OcclusionFeedback.IsInitialized())
		{
			View.ViewState->OcclusionFeedback.EndOcclusionScope(GraphBuilder);
		}
	}
}

/*
* Renders the Full Depth Prepass
*/
void FMobileSceneRenderer::RenderFullDepthPrepass(FRDGBuilder& GraphBuilder, TArrayView<FViewInfo> InViews, FSceneTextures& SceneTextures, FInstanceCullingManager& InstanceCullingManager, bool bIsSceneCaptureRenderPass)
{
	FRenderViewContextArray RenderViews;
	GetRenderViews(InViews, RenderViews);

	FRDGTextureRef DepthTargetTexture = SceneTextures.Depth.Target;

#if WITH_EDITOR
	if (ViewFamily.EngineShowFlags.As<FPrimitiveShowFlags>().Wireframe)
	{
		DepthTargetTexture = SceneTextures.EditorPrimitiveDepth;
	}
#endif

	if (DepthPass.IsRasterStencilDitherEnabled())
	{
		AddDitheredStencilFillPass(GraphBuilder, InViews, DepthTargetTexture, DepthPass);
	}

	for (FRenderViewContext& ViewContext : RenderViews)
	{
		FViewInfo& View = *ViewContext.ViewInfo;

		View.BeginRenderView();

		const bool bRenderVelocityInDepthPrePass = (Scene->GetEarlyZPassMode() == DDM_AllOpaqueNoVelocity);

		struct FFullDepthPrepassParameterCollection
		{
			FMobileRenderPassParameters PassParameters;
			FInstanceCullingDrawParams VelocityInstanceCullingDrawParams;
		};
		auto ParameterCollection = GraphBuilder.AllocParameters<FFullDepthPrepassParameterCollection>();

		auto PassParameters = &ParameterCollection->PassParameters;
		if (bShouldRenderVelocities)
		{
			PassParameters->RenderTargets[0] = FRenderTargetBinding(SceneTextures.Velocity, ERenderTargetLoadAction::EClear);
		}
		PassParameters->RenderTargets.DepthStencil = DepthPass.IsRasterStencilDitherEnabled() ?
			FDepthStencilBinding(DepthTargetTexture, ERenderTargetLoadAction::ELoad, ERenderTargetLoadAction::ELoad, FExclusiveDepthStencil::DepthWrite_StencilWrite):
			FDepthStencilBinding(DepthTargetTexture, ERenderTargetLoadAction::EClear, ERenderTargetLoadAction::EClear, FExclusiveDepthStencil::DepthWrite_StencilWrite);

		PassParameters->View = View.GetShaderParameters();
		PassParameters->MobileBasePass = CreateMobileBasePassUniformBuffer(GraphBuilder, View, EMobileBasePass::DepthPrePass, ESceneTextureSetupMode::None);
		//if the scenecolor isn't multiview but the app is, need to render as a single-view multiview due to shaders
		PassParameters->RenderTargets.MultiViewCount = (View.bIsMobileMultiViewEnabled) ? 2 : (View.Aspects.IsMobileMultiViewEnabled() ? 1 : 0);

		if (!ViewContext.bIsFirstView)
		{
			PassParameters->RenderTargets.DepthStencil.SetDepthLoadAction(ERenderTargetLoadAction::ELoad);
			PassParameters->RenderTargets.DepthStencil.SetStencilLoadAction(ERenderTargetLoadAction::ELoad);
			PassParameters->RenderTargets.DepthStencil.SetDepthStencilAccess(FExclusiveDepthStencil::DepthWrite_StencilWrite);
			if (bShouldRenderVelocities)
			{
				PassParameters->RenderTargets[0].SetLoadAction(ERenderTargetLoadAction::ELoad);
			}
		}

		BuildMeshRenderingCommands(GraphBuilder, EMeshPass::DepthPass, View, Scene->GPUScene, InstanceCullingManager, PassParameters->InstanceCullingDrawParams);
		FInstanceCullingDrawParams* VelocityInstanceCullingDrawParams = nullptr;
		if (bRenderVelocityInDepthPrePass)
		{
			VelocityInstanceCullingDrawParams = View.ParallelMeshDrawCommandPasses[EMeshPass::DepthPass] ? &ParameterCollection->VelocityInstanceCullingDrawParams : &PassParameters->InstanceCullingDrawParams;
			BuildMeshRenderingCommands(GraphBuilder, EMeshPass::Velocity, View, Scene->GPUScene, InstanceCullingManager, *VelocityInstanceCullingDrawParams);		}

			GraphBuilder.AddPass(
				RDG_EVENT_NAME("FullDepthPrepass"),
				PassParameters,
				ERDGPassFlags::Raster,
				[this, ParameterCollection, &View, VelocityInstanceCullingDrawParams](FRDGAsyncTask, FRHICommandList& RHICmdList)
				{
					auto PassParameters = &ParameterCollection->PassParameters;
					RenderPrePass(RHICmdList, View, &PassParameters->InstanceCullingDrawParams);
					if (VelocityInstanceCullingDrawParams)
					{
						RenderVelocityPass(RHICmdList, View, VelocityInstanceCullingDrawParams);
					}
				});
	}

	// Dithered transition stencil mask clear, accounting for all active viewports
	if (DepthPass.bDitheredLODTransitionsUseStencil)
	{
		AddDitheredStencilClearPass(GraphBuilder, DepthTargetTexture, ShaderPlatform, false);
	}

	FViewOcclusionQueriesPerView QueriesPerView;
	const bool bEnableOcclusionQueries = DoOcclusionQueries(ViewFamily) && !bIsSceneCaptureRenderPass;
	bool bDoOcclusionQueries = bEnableOcclusionQueries;
	if (bDoOcclusionQueries)
	{
		AllocateOcclusionTests(Scene, QueriesPerView, Views, VisibleLightInfos);
		bDoOcclusionQueries = (QueriesPerView.Num() > 0);
	}

	if (bDoOcclusionQueries)
	{
		for (FRenderViewContext& ViewContext : RenderViews)
		{
			FViewInfo& View = *ViewContext.ViewInfo;

			FMobileOcclusionPassParameters* PassParameters = GraphBuilder.AllocParameters<FMobileOcclusionPassParameters>();
			PassParameters->RenderTargets.DepthStencil = FDepthStencilBinding(DepthTargetTexture, ERenderTargetLoadAction::ELoad, ERenderTargetLoadAction::ELoad, FExclusiveDepthStencil::DepthRead_StencilRead);
			PassParameters->View = View.GetShaderParameters();
			PassParameters->OcclusionFeedback = CreateMobileOcclusionFeedbackUAV(GraphBuilder, View, &QueriesPerView[ViewContext.ViewIndex]);
			PassParameters->RenderTargets.NumOcclusionQueries = ComputeNumOcclusionQueriesToBatch();
			PassParameters->RenderTargets.MultiViewCount = (View.bIsMobileMultiViewEnabled) ? 2 : (View.Aspects.IsMobileMultiViewEnabled() ? 1 : 0);

			GraphBuilder.AddPass(
				RDG_EVENT_NAME("RenderOcclusion"),
				PassParameters,
				ERDGPassFlags::Raster | ERDGPassFlags::NeverCull,
				[this, PassParameters, ViewContext, ViewQueries = MoveTemp(QueriesPerView[ViewContext.ViewIndex])](FRHICommandList& RHICmdList)
				{
					FViewInfo& View = *ViewContext.ViewInfo;
					RenderOcclusion(RHICmdList, View, ViewQueries, PassParameters->OcclusionFeedback);
				});
		}
	}

	if (bEnableOcclusionQueries)
	{
		EndOcclusionScope(GraphBuilder, Views);
		FenceOcclusionTests(GraphBuilder);
	}
}

void FMobileSceneRenderer::RenderMaskedPrePass(FRHICommandList& RHICmdList, const FViewInfo& View, const FInstanceCullingDrawParams* DepthPassInstanceCullingDrawParams)
{
	if (bIsMaskedOnlyDepthPrepassEnabled)
	{
		RenderPrePass(RHICmdList, View, DepthPassInstanceCullingDrawParams);
	}
}

void FMobileSceneRenderer::RenderCustomRenderPassBasePass(FRDGBuilder& GraphBuilder, TArrayView<FViewInfo> InViews, FRDGTextureRef ViewFamilyTexture, FSceneTextures& SceneTextures, FMobileBasePassTextures& BasePassTextures, FInstanceCullingManager& InstanceCullingManager, bool bIncludeTranslucent)
{
	FRenderTargetBindingSlots BasePassRenderTargets;
	// Use the same subpass hints as main render, to avoid generating new PSOs 
	int32 NumAdditionalSubpasses = 0;
	if (bDeferredShading)
	{
		FColorTargets ColorTargets = GetColorTargets_Deferred(SceneTextures);
		BasePassRenderTargets = InitRenderTargetBindings_Deferred(SceneTextures, ColorTargets);
		// Match the main pass: MobileAllowFramebufferFetch can be true when the running RHI can't read the GBuffer tile-locally
		if (!FrameConfiguration->bRequiresMultiPass)
		{
			BasePassRenderTargets.SubpassHint = ESubpassHint::DeferredShadingSubpass;
			NumAdditionalSubpasses = 2;
		}
	}
	else
	{
		BasePassRenderTargets = InitRenderTargetBindings_Forward(ViewFamilyTexture, SceneTextures);
		BasePassRenderTargets.SubpassHint = ESubpassHint::DepthReadSubpass;
		NumAdditionalSubpasses = 1;
	}

	FRenderViewContextArray RenderViews;
	GetRenderViews(InViews, RenderViews);

	for (FRenderViewContext& ViewContext : RenderViews)
	{
		FViewInfo& View = *ViewContext.ViewInfo;

		struct FCustomPassParameterCollection
		{
			FMobileRenderPassParameters PassParameters;
			FInstanceCullingDrawParams SkyPassInstanceCullingDrawParams;
			FInstanceCullingDrawParams MeshDecalInstanceCullingDrawParams;
		};
		auto ParameterCollection = GraphBuilder.AllocParameters<FCustomPassParameterCollection>();

		ESceneTextureSetupMode SetupMode = (bIsFullDepthPrepassEnabled ?
			(ESceneTextureSetupMode::SceneDepth | ESceneTextureSetupMode::SceneVelocity) : ESceneTextureSetupMode::None) | ESceneTextureSetupMode::CustomDepth;
		auto PassParameters = &ParameterCollection->PassParameters;
		PassParameters->View = View.GetShaderParameters();
		PassParameters->MobileBasePass = CreateMobileBasePassUniformBuffer(GraphBuilder, View, EMobileBasePass::Opaque, SetupMode, BasePassTextures);
		PassParameters->RenderTargets = BasePassRenderTargets;

		FMobileRenderPassParameters* TranslucencyPassParameters = nullptr;
		if (bIncludeTranslucent)
		{
			TranslucencyPassParameters = GraphBuilder.AllocParameters<FMobileRenderPassParameters>();
			TranslucencyPassParameters->View = View.GetShaderParameters();
			TranslucencyPassParameters->RenderTargets[0] = BasePassRenderTargets[0];
			TranslucencyPassParameters->RenderTargets[0].SetLoadAction(ERenderTargetLoadAction::ELoad);
			TranslucencyPassParameters->RenderTargets.DepthStencil = BasePassRenderTargets.DepthStencil;
			TranslucencyPassParameters->RenderTargets.DepthStencil.SetResolveTexture(nullptr);
			TranslucencyPassParameters->RenderTargets.DepthStencil.SetDepthLoadAction(ERenderTargetLoadAction::ELoad);
			TranslucencyPassParameters->RenderTargets.DepthStencil.SetStencilLoadAction(ERenderTargetLoadAction::ELoad);
			TranslucencyPassParameters->RenderTargets.DepthStencil.SetDepthStencilAccess(FExclusiveDepthStencil::DepthRead_StencilWrite);
		}

		BuildMeshRenderingCommands(GraphBuilder, EMeshPass::BasePass, View, Scene->GPUScene, InstanceCullingManager, PassParameters->InstanceCullingDrawParams);
		BuildMeshRenderingCommands(GraphBuilder, EMeshPass::SkyPass, View, Scene->GPUScene, InstanceCullingManager, ParameterCollection->SkyPassInstanceCullingDrawParams);

		const EDecalRenderTargetMode DecalRenderTargetMode = bDeferredShading ? EDecalRenderTargetMode::SceneColorAndGBuffer : EDecalRenderTargetMode::SceneColor;

		if (NumAdditionalSubpasses > 0)
		{
			// The mesh decal pass RenderDecals draws below.
			BuildMeshRenderingCommands(
				GraphBuilder,
				DecalRendering::GetMeshPassType(DecalRenderTargetMode),
				View, Scene->GPUScene, InstanceCullingManager, ParameterCollection->MeshDecalInstanceCullingDrawParams);
		}

		if (bIncludeTranslucent)
		{
			BuildMeshRenderingCommands(GraphBuilder, EMeshPass::TranslucencyAll, View, Scene->GPUScene, InstanceCullingManager, TranslucencyPassParameters->InstanceCullingDrawParams);
		}

		GraphBuilder.AddPass(
			RDG_EVENT_NAME("RenderMobileBasePass"),
			PassParameters,
			ERDGPassFlags::Raster,
			[this, DecalRenderTargetMode, ParameterCollection, ViewContext, NumAdditionalSubpasses](FRHICommandList& RHICmdList)
			{
				FViewInfo& View = *ViewContext.ViewInfo;
				auto PassParameters = &ParameterCollection->PassParameters;
				RenderMobileBasePass(RHICmdList, View, &PassParameters->InstanceCullingDrawParams, &ParameterCollection->SkyPassInstanceCullingDrawParams);

				for (int32 AddSubpass = 0; AddSubpass < NumAdditionalSubpasses; ++AddSubpass)
				{
					RHICmdList.NextSubpass();
					if (AddSubpass == 0)
					{
						RenderDecals(RHICmdList, View, DecalRenderTargetMode, &ParameterCollection->MeshDecalInstanceCullingDrawParams);
					}
				}
			});

		// Decals are rendered as the first subpass above -- if no subpasses, render them as a separate pass.
		if (NumAdditionalSubpasses == 0)
		{
			BasePassRenderTargets.Enumerate([](FRenderTargetBinding& RenderTarget) {
				RenderTarget.SetLoadAction(ERenderTargetLoadAction::ELoad);
			});
			BasePassRenderTargets.DepthStencil.SetDepthLoadAction(ERenderTargetLoadAction::ELoad);
			BasePassRenderTargets.DepthStencil.SetStencilLoadAction(ERenderTargetLoadAction::ELoad);
			BasePassRenderTargets.DepthStencil.SetDepthStencilAccess(FExclusiveDepthStencil::DepthRead_StencilWrite);

			RenderDeferredMultiPassDecals(GraphBuilder, View, SceneTextures, InstanceCullingManager);
		}

		if (!bIsFullDepthPrepassEnabled)
		{
			AddResolveSceneDepthPass(GraphBuilder, View, SceneTextures.Depth);
		}
		if (bRequiresSceneDepthAux)
		{
			AddResolveSceneColorPass(GraphBuilder, View, SceneTextures.DepthAux);
		}

		if (bIncludeTranslucent)
		{
			const ESceneTextureSetupMode TranslucencySetupMode = SetupMode | ESceneTextureSetupMode::GBuffers | ESceneTextureSetupMode::SceneDepth | ESceneTextureSetupMode::SceneDepthAux;
			TranslucencyPassParameters->MobileBasePass = CreateMobileBasePassUniformBuffer(GraphBuilder, View, EMobileBasePass::Translucent, TranslucencySetupMode);

			// Custom render passes run all translucency in a single pass
			const bool bRenderTranslucency = ShouldRenderMobileTranslucency(*ViewContext.ViewInfo, ETranslucencyPass::TPT_AllTranslucency, InViews);

			GraphBuilder.AddPass(
				RDG_EVENT_NAME("RenderMobileTranslucentPass"),
				TranslucencyPassParameters,
				ERDGPassFlags::Raster,
				[this, TranslucencyPassParameters, ViewContext, bRenderTranslucency](FRDGAsyncTask, FRHICommandList& RHICmdList)
				{
					if (bRenderTranslucency)
					{
						RenderTranslucency(RHICmdList, *ViewContext.ViewInfo, EMeshPass::TranslucencyAll, &TranslucencyPassParameters->InstanceCullingDrawParams);
					}
				});
		}
	}
}

void FMobileSceneRenderer::Render(FRDGBuilder& GraphBuilder, const FSceneRenderUpdateInputs* SceneUpdateInputs)
{
	const ERendererOutput RendererOutput = GetRendererOutput();
	const bool bShadowOnlyTimeslice = IsShadowOnlyTimeslice_RT(&ViewFamily, Scene);
	const bool bRendererOutputFinalSceneColor = (RendererOutput != ERendererOutput::DepthPrepassOnly) && !bShadowOnlyTimeslice;
	FOITSceneExtension& OITExtension = Scene->GetExtension<FOITSceneExtension>();
	const FDistanceFieldSceneExtension& DistanceFieldExtension = Scene->GetExtension<FDistanceFieldSceneExtension>();
	FLightFunctionAtlasSceneRenderer& LightFunctionAtlasRenderer = GetSceneExtensionRenderer<FLightFunctionAtlasSceneRenderer>();
	FDistanceFieldSceneRenderer& DistanceFieldRenderer = GetSceneExtensionRenderer<FDistanceFieldSceneRenderer>();
	const FReflectionEnvironmentSceneExtension& ReflectionExtension = Scene->GetExtension<FReflectionEnvironmentSceneExtension>();
	FReflectionEnvironmentSceneExtension::FRenderer& ReflectionRenderer = GetSceneExtensionRenderer<FReflectionEnvironmentSceneExtension::FRenderer>();
	const FHairStrandsSceneExtension& HairStrandsExtension = Scene->GetExtension<FHairStrandsSceneExtension>();
	FHeightFogSceneRenderer& HeightFogRenderer = GetSceneExtensionRenderer<FHeightFogSceneRenderer>();

	// Allow GPU cost of scene captures to be distinguished from main views, useful for profiling the amortized GPU cost of runtime reflection captures.
	RDG_RHI_EVENT_SCOPE_CONDITIONAL_STAT(GraphBuilder, MobileSceneRender,    MobileSceneRender,    !Views[0].bIsSceneCapture);
	RDG_RHI_EVENT_SCOPE_CONDITIONAL_STAT(GraphBuilder, CapMobileSceneRender, CapMobileSceneRender,  Views[0].bIsSceneCapture);

	IVisibilityTaskData* VisibilityTaskData = OnRenderBegin(GraphBuilder, SceneUpdateInputs);

	FRDGExternalAccessQueue ExternalAccessQueue;

	// If we're rendering with async compute then render shadows after the prepass
	// We don't do this in the general case because it is slower on some platforms
	extern int32 GDFShadowAsyncCompute;
	const bool bRenderShadowsAfterPrepass = !!GDFShadowAsyncCompute && bIsFullDepthPrepassEnabled;

	if (SceneUpdateInputs)
	{
		static auto CVarDistanceFieldShadowQuality = IConsoleManager::Get().FindConsoleVariable(TEXT("r.DFShadowQuality"));

		bool bAnyRendererUsesLumen = false;
		for (const FSceneRenderer* Renderer : SceneUpdateInputs->Renderers)
		{
			for (const FViewInfo& View : Renderer->Views)
			{
				bAnyRendererUsesLumen |= Renderer->IsLumenEnabled(View);
			}
		}

		if (IsMobileDistanceFieldEnabled(ShaderPlatform)
			&& ((CVarDistanceFieldShadowQuality != nullptr && CVarDistanceFieldShadowQuality->GetInt() > 0) || bAnyRendererUsesLumen))
		{
			// It's necessary to check all scene renderers when deciding whether to update distance field scene data, as depth
			// only scene captures and shadow only timeslices don't use distance fields, and would otherwise skip their update.
			// The first renderer in a batch is responsible for scene updates required by other renderers.
			for (const FSceneRenderer* Renderer : SceneUpdateInputs->Renderers)
			{
				if (Renderer->GetRendererOutput() != ERendererOutput::DepthPrepassOnly && !IsShadowOnlyTimeslice_RT(&Renderer->ViewFamily, Scene))
				{
					const FSceneViewFamily& Family = Renderer->ViewFamily;
					const FEngineShowFlags& EngineShowFlags = Family.EngineShowFlags;
					const FSceneView& View = *Family.Views[0];

					// Runtime reflection captures should support distance field shadows.  Offline reflection captures do not
					if (EngineShowFlags.As<FLightingShowFlags>().Lighting && !EngineShowFlags.As<FVisualizeShowFlags>().VisualizeLightCulling && !Family.UseDebugViewPS() && (!View.bIsReflectionCapture || View.IsRuntimeReflectionCapture()) && !View.bIsPlanarReflection)
					{
						UpdateGlobalDistanceFieldViewOrigin(*SceneUpdateInputs);
						PrepareDistanceFieldScene(GraphBuilder, ExternalAccessQueue, *SceneUpdateInputs);
						break;
					}
				}
			}
		}
	}

	ExternalAccessQueue.Submit(GraphBuilder);

	GPU_MESSAGE_SCOPE(GraphBuilder);

	// Establish scene primitive count (must be done after UpdateAllPrimitiveSceneInfos)
	FGPUSceneScopeBeginEndHelper GPUSceneScopeBeginEndHelper(GraphBuilder, Scene->GPUScene, GPUSceneDynamicContext);

	CSV_SCOPED_TIMING_STAT_EXCLUSIVE(RenderOther);
	QUICK_SCOPE_CYCLE_COUNTER(STAT_FMobileSceneRenderer_Render);

	FSceneTexturesConfig& SceneTexturesConfig = GetActiveSceneTexturesConfig();

	// Initialize global system textures (pass-through if already initialized).
	GSystemTextures.InitializeTextures(GraphBuilder.RHICmdList, FeatureLevel);

	FRDGSystemTextures::Create(GraphBuilder);

	ShaderPrint::BeginViews(GraphBuilder, Views);

	ON_SCOPE_EXIT
	{
		ShaderPrint::EndViews(Views);
	};

	TUniquePtr<FVirtualTextureUpdater> VirtualTextureUpdater;

	if (bUseVirtualTexturing)
	{
		FVirtualTextureUpdateSettings Settings(ViewFamily);

		// Disable VT feedback for runtime reflection captures.  These are low resolution (usually) one-time
		// renders at a given location, so it's not worth the overhead.
		if (Views.Num() && Views[0].IsRuntimeReflectionCapture())
		{
			Settings.EnableFeedback(false);
		}

		FVirtualTextureSystem& VirtualTextureSystem = FVirtualTextureSystem::Get();
		VirtualTextureSystem.SyncRegistry(GraphBuilder, this, Settings);
		VirtualTextureUpdater = VirtualTextureSystem.LaunchUpdate(GraphBuilder, FeatureLevel, Settings);
		VirtualTextureFeedbackBegin(GraphBuilder, Views, SceneTexturesConfig.Extent);
	}

	// Substrate initialization is always run even when not enabled.
	ShadingEnergyConservation::Init(GraphBuilder, Views);
	if (Substrate::IsSubstrateEnabled())
	{
		for (FViewInfo& View : Views)
		{
			FGlintShadingLUTsStateData::Init(GraphBuilder, View);
		}
	}

	if (bRendererOutputFinalSceneColor)
	{
		// Important that this uses consistent logic throughout the frame, so evaluate once and pass in the flag from here
		// NOTE: Must be done after  system texture initialization
        const bool bEnableVirtualShadowMaps = ViewFamily.EngineShowFlags.As<FLightingShowFlags>().DynamicShadows;
		// The mobile renderer draws no virtual shadow map visualizations.
		VirtualShadowMapArray.Initialize(GraphBuilder, Scene->GetVirtualShadowMapCache(), bEnableVirtualShadowMaps, ViewFamily.EngineShowFlags, {});
	}

	FInitViewTaskDatas InitViewTaskDatas(VisibilityTaskData);

	FLumenSceneRenderer* LumenRenderer = GetSceneExtensionRendererPtr<FLumenSceneRenderer>();
	// The Lumen light gather reads light function atlas indices on a task, so the update runs as a task before it.
	UE::Tasks::FTask UpdateLightFunctionAtlasTask;
	if (LumenRenderer && bRendererOutputFinalSceneColor
		&& Views.ContainsByPredicate([this](const FViewInfo& View) { return IsLumenGIEnabled(View); }))
	{
		if (LightFunctionAtlasRenderer.GetLightFunctionAtlas().IsLightFunctionAtlasEnabled())
		{
			auto Params = Scene->LightSceneData.MakeParameters()
				.Read(Scene->LightSceneData.LightSceneInfoCompact);

			UpdateLightFunctionAtlasTask = SceneData::AddProcessingTask(Params, [&LightFunctionAtlasRenderer]()
			{
				LightFunctionAtlasRenderer.UpdateLightFunctionAtlasTaskFunction();
			});
		}

		// No Lumen reflections (ReflectionsMethod stays disabled): the reflection captures keep the specular, with the gather's rough specular.
		InitViewTaskDatas.LumenFrameTemporaries = GraphBuilder.AllocObject<FLumenSceneFrameTemporaries>(Views, GetLumenViewMethods());
		LumenRenderer->BeginUpdateSurfaceCacheTasks(GraphBuilder, *InitViewTaskDatas.LumenFrameTemporaries);
		LumenRenderer->BeginGatherLights(*InitViewTaskDatas.LumenFrameTemporaries, InitViewTaskDatas.LumenDirectLighting, VisibilityTaskData, UpdateLightFunctionAtlasTask);
	}
	else if (LumenRenderer && !LumenDiffuseIndirect::IsAllowed())
	{
		// BeginUpdateSurfaceCacheTasks frees the surface cache when scalability disallows Lumen, but it doesn't run then.
		Lumen::GetLumenSceneData(*Scene, Views[0]).ReleaseAtlas();
	}

	GetSceneExtensionsRenderers().PreInitViews(GraphBuilder);

	FRendererViewDataManager& ViewDataManager = *GraphBuilder.AllocObject<FRendererViewDataManager>(GraphBuilder, *Scene, GetSceneUniforms(), AllViews);
	FInstanceCullingManager& InstanceCullingManager = *GraphBuilder.AllocObject<FInstanceCullingManager>(GraphBuilder, *Scene, GetSceneUniforms(), ViewDataManager);

	// Find the visible primitives and prepare targets and buffers for rendering
	InitViews(GraphBuilder, SceneTexturesConfig, InstanceCullingManager, VirtualTextureUpdater.Get(), InitViewTaskDatas);

	const bool bDoOcclusionQueries = DoOcclusionQueries(ViewFamily);
	if (bRendererOutputFinalSceneColor && bDoOcclusionQueries)
	{
		BeginOcclusionScope(GraphBuilder, Views);
	}

	GetSceneExtensionsRenderers().PostGatherDynamicMeshElements(GraphBuilder);

	// Notify the FX system that the scene is about to be rendered.
	// TODO: These should probably be moved to scene extensions
	if (FXSystem)
	{
		FXSystem->PreRender(GraphBuilder, GetSceneViews(), GetSceneUniforms(), true /*bAllowGPUParticleUpdate*/);
		for (FGPUSortManager* GPUSortManager : FGPUSortManagerSceneExtension::GetManagers(Scene, FXSystem))
		{
			// if GPUSortManager::OnPostRenderOpaque is called below (from RenderOpaqueFX) we must also call OnPreRender (as it sets up
			// the internal state of the GPUSortManager).  Any optimization to skip this block needs to take that into consideration.
			GPUSortManager->OnPreRender(GraphBuilder);
		}
	}

	{
		RDG_CSV_STAT_EXCLUSIVE_SCOPE(GraphBuilder, UpdateGPUScene);

		for (int32 ViewIndex = 0; ViewIndex < AllViews.Num(); ViewIndex++)
		{
			FViewInfo& View = *AllViews[ViewIndex];
			Scene->GPUScene.UploadDynamicPrimitiveShaderDataForView(GraphBuilder, View);
			Scene->GPUScene.DebugRender(GraphBuilder, GetSceneUniforms(), View);
		}
	}
	
	GetSceneExtensionsRenderers().UpdateViewData(GraphBuilder, ViewDataManager);

	// Allow scene extensions to affect the scene uniform buffer
	GetSceneExtensionsRenderers().UpdateSceneUniformBuffer(GraphBuilder, GetSceneUniforms());

	InstanceCullingManager.BeginDeferredCulling(GraphBuilder);

	GetSceneExtensionsRenderers().PreRender(GraphBuilder);
	UE::RenderScene::GetPreRenderDelegate().Broadcast(GraphBuilder);

	FSceneTextures::InitializeViewFamily(GraphBuilder, ViewFamily, FamilySize);
	FSceneTextures& SceneTextures = GetActiveSceneTextures();

	Substrate::InitialiseSubstrateFrameSceneData(GraphBuilder, *Scene, ViewFamily, AllViews, ShaderPlatform);

	FSortedLightSetSceneInfo& SortedLightSet = *GraphBuilder.AllocObject<FSortedLightSetSceneInfo>();

	SceneTextures.SetupMode = ESceneTextureSetupMode::None;
	SceneTextures.UniformBuffer = CreateSceneTextureUniformBuffer(GraphBuilder, &SceneTextures, SceneTextures.SetupMode);

	// We must have a full depth buffer in order to render half res and upsample
	const bool bUseHalfResLocalFogVolume = bIsFullDepthPrepassEnabled && IsLocalFogVolumeHalfResolution();

	if (bRendererOutputFinalSceneColor)
	{
		if (bUseVirtualTexturing)
		{
			FVirtualTextureSystem::Get().EndUpdate(GraphBuilder, MoveTemp(VirtualTextureUpdater), FeatureLevel);
			FVirtualTextureSystem::Get().FinalizeRequests(GraphBuilder, this);
		}

		const bool bVisualizeCSMOverlay = Views.Num() > 0 && UE::Renderer::CSMOverlay::HasEndpointRequest(Views[0]);
		const bool bNeedsForwardLightData =	bDeferredShading || bEnableClusteredLocalLights || bEnableClusteredReflections || bVisualizeCSMOverlay;

		if (bNeedsForwardLightData)
		{
			RDG_CSV_STAT_EXCLUSIVE_SCOPE(GraphBuilder, SortLights);
			// Shadows are applied in clustered shading on mobile forward and separately on mobile deferred.
			bool bShadowedLightsInClustered = FrameConfiguration->bRequiresShadowProjections && !bDeferredShading;

			// This task needs to run before any other functions gathering lights for upload on GPU, for light function indices to be assigned to lights.
			if (UpdateLightFunctionAtlasTask.IsValid())
			{
				UpdateLightFunctionAtlasTask.Wait();
			}
			else
			{
				LightFunctionAtlasRenderer.UpdateLightFunctionAtlasTaskFunction();
			}

			GatherAndSortLights(SortedLightSet, bShadowedLightsInClustered);

			const int32 NumReflectionCaptures = Views[0].NumBoxReflectionCaptures + Views[0].NumSphereReflectionCaptures;
			const bool bCullLightsToGrid = (((bEnableClusteredReflections || bDeferredShading) && NumReflectionCaptures > 0) || bEnableClusteredLocalLights	|| bVisualizeCSMOverlay);
			GetSceneExtensionRenderer<FLightGridSceneRenderer>().PrepareForwardLightData(GraphBuilder, bCullLightsToGrid, SortedLightSet, VisibleLightInfos, /* BuildWorldLightGridViews */ {});

			LightFunctionAtlasRenderer.GetLightFunctionAtlas().RenderLightFunctionAtlas(GraphBuilder, Views);
		}
		else
		{
			SetDummyForwardLightUniformBufferOnViews(GraphBuilder, ShaderPlatform, Views);
		}

		CSV_CUSTOM_STAT(LightCount, All, float(SortedLightSet.SortedLights.Num()), ECsvCustomStatOp::Set);
		CSV_CUSTOM_STAT(LightCount, Batched, float(SortedLightSet.UnbatchedLightStart), ECsvCustomStatOp::Set);
		CSV_CUSTOM_STAT(LightCount, Unbatched, float(SortedLightSet.SortedLights.Num()) - float(SortedLightSet.UnbatchedLightStart), ECsvCustomStatOp::Set);

		// Generate the Sky/Atmosphere look up tables
		const bool bShouldRenderSkyAtmosphere = ShouldRenderSkyAtmosphere(Scene, ViewFamily.EngineShowFlags);
		if (bShouldRenderSkyAtmosphere)
		{
			FSkyAtmosphereSceneRenderer& SkyRenderer = GetSceneExtensionRenderer<FSkyAtmosphereSceneRenderer>();
			SkyRenderer.RenderSkyAtmosphereLookUpTables(GraphBuilder, VisibleLightInfos, VirtualShadowMapArray);
			SkyRenderer.CommitLookUpTables(GraphBuilder, /* out */ ExternalAccessQueue);
		}

		// Run local fog volume initialization before base pass and volumetric fog for all the culled instance instance data to be ready.
		InitLocalFogVolumesForViews(Scene, Views, ViewFamily, GraphBuilder, HeightFogRenderer.ShouldRenderMobileVolumetricFog(), bUseHalfResLocalFogVolume);

		// Run ambient lighting volume initialization alongside the fog volume initialization so the per-view tile data is ready for the base pass.
		InitAmbientLightingVolumesForViews(Scene, Views, ViewFamily, GraphBuilder);

		if (bRendererOutputFinalSceneColor && Views.Num() > 0)
		{
			FViewInfo& MainView = Views[0];
			const bool bRealTimeSkyCaptureEnabled = (bShouldRenderSkyAtmosphere || MainView.SkyMeshBatches.Num() > 0) && ReflectionExtension.IsSkyLightRealTimeCaptureEnabled() && ViewFamily.EngineShowFlags.As<FLightingShowFlags>().SkyLighting;
			if (bRealTimeSkyCaptureEnabled)
			{
				// We must execute the submit for transition of SkyAtmosphere resources to happen (see FSkyAtmosphereSceneRenderer::CommitLookUpTables) and avoid validation error.
				ExternalAccessQueue.Submit(GraphBuilder);

				const bool bShouldRenderVolumetricCloud = false; // Not supported on the mobile renderer.
				ReflectionRenderer.CaptureSkyEnvMap(GraphBuilder, bShouldRenderSkyAtmosphere, bShouldRenderVolumetricCloud, InstanceCullingManager, ExternalAccessQueue);

				UpdateSkyReflectionUniformBuffer(GraphBuilder.RHICmdList);
			}
		}

		// Hair update
		if (IsHairStrandsEnabled(EHairStrandsShaderType::All, Scene->GetShaderPlatform()) && RendererOutput != ERendererOutput::DepthPrepassOnly)
		{
			FHairStrandsBookmarkParameters& HairStrandsBookmarkParameters = *GraphBuilder.AllocObject<FHairStrandsBookmarkParameters>();
			CreateHairStrandsBookmarkParameters(Scene, Views, AllViews, HairStrandsBookmarkParameters);
			FHairTransientResources* TransientResources = HairStrandsExtension.GetTransientResources();
			check(TransientResources);
			HairStrandsBookmarkParameters.TransientResources = TransientResources;

			// Not need for hair uniform buffer, as this is only used for strands rendering
			// If some shader refers to it, we can create a default one with HairStrands::CreateDefaultHairStrandsViewUniformBuffer(GraphBuilder, View);
			for (FViewInfo& View : Views)
			{
				View.HairStrandsViewData.UniformBuffer = nullptr;
			}

			// Interpolation needs to happen after the skin cache run as there is a dependency 
			// on the skin cache output.
			const bool bRunHairStrands = HairStrandsBookmarkParameters.HasInstances() && (Views.Num() > 0);
			if (bRunHairStrands)
			{
				// 1. Update groom visible in primary views
				RunHairStrandsBookmark(GraphBuilder, EHairStrandsBookmark::ProcessCardsAndMeshesInterpolation_PrimaryView, HairStrandsBookmarkParameters);

				// 2. Update groom only visible in shadow 
				// For now, not running on mobile to keep computation light
				// UpdateHairStrandsBookmarkParameters(Scene, Views, HairStrandsBookmarkParameters);
				// RunHairStrandsBookmark(GraphBuilder, EHairStrandsBookmark::ProcessCardsAndMeshesInterpolation_ShadowView, HairStrandsBookmarkParameters);
			}
		}
		if (!bRenderShadowsAfterPrepass)
		{
			RenderShadowDepthMaps(GraphBuilder, nullptr, InstanceCullingManager, ExternalAccessQueue);
			GraphBuilder.AddDispatchHint();
		}
		ExternalAccessQueue.Submit(GraphBuilder);

		// After the sky atmosphere LUTs and the sky capture, which the Lumen scene lighting reads.
		if (InitViewTaskDatas.LumenFrameTemporaries)
		{
			LLM_SCOPE_BYTAG(Lumen);
			LumenRenderer->UpdateSurfaceCache(GraphBuilder, *InitViewTaskDatas.LumenFrameTemporaries);
			LumenRenderer->BeginGatheringSurfaceCacheFeedback(GraphBuilder, Views[0], *InitViewTaskDatas.LumenFrameTemporaries);
			LumenRenderer->RenderSurfaceCacheLighting(GraphBuilder, *InitViewTaskDatas.LumenFrameTemporaries, InitViewTaskDatas.LumenDirectLighting);
		}

		// Custom depth
		// bShouldRenderCustomDepth has been initialized in InitViews on mobile platform
		if (bShouldRenderCustomDepth)
		{
			RenderCustomDepthPass(GraphBuilder, SceneTextures.CustomDepth, SceneTextures.GetSceneTextureShaderParameters(FeatureLevel), {}, {});
		}
	}
	else
	{
		if (bShadowOnlyTimeslice)
		{
			RenderShadowDepthMaps(GraphBuilder, nullptr, InstanceCullingManager, ExternalAccessQueue);
			ExternalAccessQueue.Submit(GraphBuilder);
		}

		SetDummyLocalFogVolumeForViews(GraphBuilder, Views);
		SetDummyAmbientLightingVolumeForViews(GraphBuilder, Views);
	}
	
	// Sort objects' triangles
	for (FViewInfo& View : Views)
	{
		if (View.ShouldRenderView() && OIT::IsSortedTrianglesEnabled(View.GetShaderPlatform()))
		{
			OIT::AddSortTrianglesPass(GraphBuilder, View, OITExtension, FTriangleSortingOrder::BackToFront);
		}
	}

	FRDGTextureRef ViewFamilyTexture = TryCreateViewFamilyTexture(GraphBuilder, ViewFamily);
	FRDGTextureRef ViewFamilyDepthTexture = TryCreateViewFamilyDepthTexture(GraphBuilder, ViewFamily);

	const FRDGSystemTextures& SystemTextures = FRDGSystemTextures::Get(GraphBuilder);

	RenderWaterInfoTexture(GraphBuilder, *this, Scene);

	FViewInfo* MainView = Views.Num() > 0 ? &Views[0] : nullptr;
	const bool bIsMobileMultiView = SceneTextures.Config.bRequireMultiView || (MainView && MainView->Aspects.IsMobileMultiViewEnabled());

	FMobileBasePassTextures BasePassTextures{};

	if (CustomRenderPassInfos.Num() > 0)
	{
		QUICK_SCOPE_CYCLE_COUNTER(STAT_CustomRenderPasses);
		RDG_EVENT_SCOPE_STAT(GraphBuilder, CustomRenderPasses, "CustomRenderPasses");

		for (int32 i = 0; i < CustomRenderPassInfos.Num(); ++i)
		{
			FCustomRenderPassBase* CustomRenderPass = CustomRenderPassInfos[i].CustomRenderPass;
			TArray<FViewInfo>& CustomRenderPassViews = CustomRenderPassInfos[i].Views;
			check(CustomRenderPass);

			const FSceneCaptureCustomRenderPassUserData& SceneCaptureUserData = FSceneCaptureCustomRenderPassUserData::Get(CustomRenderPass);
			bool bNeedGBufferC = !SceneCaptureUserData.UserSceneTextureBaseColor.IsNone() || CustomRenderPass->GetSceneCaptureSource() == SCS_BaseColor;
			bool bNeedGBufferA = !SceneCaptureUserData.UserSceneTextureNormal.IsNone() || CustomRenderPass->GetSceneCaptureSource() == SCS_Normal;

			// Initialize scene textures if owned by this Custom Render Pass (not reusing the main view family).
			FViewFamilyInfo& CustomRenderPassViewFamily = CustomRenderPassInfos[i].ViewFamily;
			if (CustomRenderPassViewFamily.IsSceneTexturesOwner())
			{
				// If we are reading back GBuffer textures, they can't be memoryless.
				for (uint32 Layout = 0; Layout < GBL_Num; ++Layout)
				{
					FGBufferBindings& Bindings = CustomRenderPassViewFamily.SceneTexturesConfig.GBufferBindings[Layout];
					if (bNeedGBufferC)
					{
						Bindings.GBufferC.Flags &= ~TexCreate_Memoryless;
					}
					if (bNeedGBufferA)
					{
						Bindings.GBufferA.Flags &= ~TexCreate_Memoryless;
					}
				}

				FSceneTextures::InitializeViewFamily(GraphBuilder, CustomRenderPassViewFamily, FamilySize);
				Substrate::InitialiseSubstrateFrameSceneData(GraphBuilder, *Scene, CustomRenderPassViewFamily, AllViews, ShaderPlatform);
			}
			FSceneTextures& CustomRenderPassSceneTextures = CustomRenderPassViewFamily.GetSceneTextures();

			// We want to reset the scene texture uniform buffer to its original state after custom render passes,
			// so they can't affect downstream rendering.
			ESceneTextureSetupMode OriginalSceneTextureSetupMode = CustomRenderPassSceneTextures.SetupMode;
			TRDGUniformBufferRef<FSceneTextureUniformParameters> OriginalSceneTextureUniformBuffer = CustomRenderPassSceneTextures.UniformBuffer;

			CustomRenderPass->BeginPass(GraphBuilder);

			{
				QUICK_SCOPE_CYCLE_COUNTER(STAT_CustomRenderPass);
				RDG_EVENT_SCOPE(GraphBuilder, "CustomRenderPass[%d] %s", i, *CustomRenderPass->GetDebugName());

				CustomRenderPass->PreRender(GraphBuilder);

				// Setup dummy uniform buffer parameters for fog volume.
				SetDummyLocalFogVolumeForViews(GraphBuilder, CustomRenderPassViews);
				SetDummyAmbientLightingVolumeForViews(GraphBuilder, CustomRenderPassViews);

				if (bIsFullDepthPrepassEnabled)
				{
					RenderFullDepthPrepass(GraphBuilder, CustomRenderPassViews, CustomRenderPassSceneTextures, InstanceCullingManager, true);
					if (!bRequiresSceneDepthAux)
					{
						AddResolveSceneDepthPass(GraphBuilder, CustomRenderPassViews, CustomRenderPassSceneTextures.Depth);
					}
				}

				// Render base pass if the custom pass requires it. Otherwise if full depth prepass is not enabled, then depth is generated in the base pass.
				const bool bRenderBasePass = CustomRenderPass->GetRenderMode() == FCustomRenderPassBase::ERenderMode::DepthAndBasePass || (CustomRenderPass->GetRenderMode() == FCustomRenderPassBase::ERenderMode::DepthPass && !bIsFullDepthPrepassEnabled);
				if (bRenderBasePass)
				{
					FMobileBasePassTextures CustomRenderPassBasePassTextures{};

					if (CustomRenderPass->GetRenderMode() == FCustomRenderPassBase::ERenderMode::DepthAndBasePass && bRequiresDBufferDecals)
					{
						// If mobile multi-view is enabled, force separate DBuffer textures to be allocated.  Multi-view causes the DBuffer textures to be allocated as array
						// textures, and the concern is that could cause issues with Custom Render Passes.  We also need separate DBuffer textures if this view allocates its
						// own scene textures, as the scene texture resolution will be different than the main view in that case.
						if (CustomRenderPassViewFamily.IsSceneTexturesOwner() || bIsMobileMultiView)
						{
							CustomRenderPassBasePassTextures.DBufferTextures = CreateDBufferTextures(GraphBuilder, CustomRenderPassSceneTextures.Config.Extent, ShaderPlatform);
						}
						else
						{
							// Sharing main renderer DBuffer textures, allocate them if not yet allocated.  Note that scene texture extents for custom render passes are the
							// same as the main view(s), as upstream scene texture extent calculation logic ensures the extent is a union of all views rendered in the frame,
							// including Scene Captures and Custom Render Passes.  The exception is if bExcludeFromSceneTextureExtents is set, which excludes the given
							// Scene Capture (or Custom Render Pass) from extent calculations.  In that case, IsSceneTexturesOwner() will be true, and the code above runs.
							if (!BasePassTextures.DBufferTextures.DBufferA && !BasePassTextures.DBufferTextures.DBufferATexArray)
							{
								BasePassTextures.DBufferTextures = CreateDBufferTextures(GraphBuilder, SceneTextures.Config.Extent, ShaderPlatform, bIsMobileMultiView);
							}
							CustomRenderPassBasePassTextures.DBufferTextures = BasePassTextures.DBufferTextures;
						}
						RenderDBuffer(GraphBuilder, CustomRenderPassViews, CustomRenderPassSceneTextures, CustomRenderPassBasePassTextures.DBufferTextures);
					}

					RenderCustomRenderPassBasePass(GraphBuilder, CustomRenderPassViews, ViewFamilyTexture, CustomRenderPassSceneTextures, CustomRenderPassBasePassTextures, InstanceCullingManager, CustomRenderPass->IsTranslucentIncluded());
				}

				// Views with no visible primitives skip the depth and base passes, clear what the copy below reads
				if (!CustomRenderPassViews.ContainsByPredicate([](const FViewInfo& View) { return !View.bHasNoVisiblePrimitive; }))
				{
					const auto CanClear = [](FRDGTextureRef Texture) { return Texture && !EnumHasAnyFlags(Texture->Desc.Flags, TexCreate_Memoryless); };
					if (CanClear(CustomRenderPassSceneTextures.Depth.Resolve))
					{
						AddClearDepthStencilPass(GraphBuilder, CustomRenderPassSceneTextures.Depth.Resolve);
					}
					if (bRenderBasePass && CanClear(CustomRenderPassSceneTextures.Color.Resolve))
					{
						AddClearRenderTargetPass(GraphBuilder, CustomRenderPassSceneTextures.Color.Resolve);
					}
					if (bRenderBasePass && bRequiresSceneDepthAux && CanClear(CustomRenderPassSceneTextures.DepthAux.Resolve))
					{
						AddClearRenderTargetPass(GraphBuilder, CustomRenderPassSceneTextures.DepthAux.Resolve);
					}
				}

				CustomRenderPassSceneTextures.SetupMode = ESceneTextureSetupMode::SceneDepth;
				if (bRenderBasePass)
				{
					CustomRenderPassSceneTextures.SetupMode |= ESceneTextureSetupMode::SceneColor | ESceneTextureSetupMode::SceneDepthAux;
				}

				if (!IsForwardShadingEnabled(ViewFamily.GetShaderPlatform()))
				{
					if (bNeedGBufferC)
					{
						CustomRenderPassSceneTextures.SetupMode |= ESceneTextureSetupMode::GBufferC;
					}
					if (bNeedGBufferA)
					{
						CustomRenderPassSceneTextures.SetupMode |= ESceneTextureSetupMode::GBufferA;
					}
				}

				CustomRenderPassSceneTextures.UniformBuffer = CreateSceneTextureUniformBuffer(GraphBuilder, &CustomRenderPassSceneTextures, CustomRenderPassSceneTextures.SetupMode);

				CopySceneCaptureComponentToTarget(GraphBuilder, CustomRenderPassSceneTextures, CustomRenderPass->GetRenderTargetTexture(), ViewFamily, CustomRenderPassViews);

				if (!IsForwardShadingEnabled(ViewFamily.GetShaderPlatform()))
				{
					if (!SceneCaptureUserData.UserSceneTextureBaseColor.IsNone())
					{
						// User Scene Textures are stored to "SceneTextures" for downstream use, not in "CustomRenderPassSceneTextures", only used during Custom Render Pass rendering
						bool bFirstRender;
						FRDGTextureRef BaseColorSceneTexture = SceneTextures.FindOrAddUserSceneTexture(GraphBuilder, 0, SceneCaptureUserData.UserSceneTextureBaseColor, SceneCaptureUserData.SceneTextureDivisor, bFirstRender, nullptr, CustomRenderPassViews[0].ViewRect);
#if !(UE_BUILD_SHIPPING)
						SceneTextures.UserSceneTextureEvents.Add({ EUserSceneTextureEvent::CustomRenderPass, NAME_None, (uint16)FCustomRenderPassBase::ERenderOutput::BaseColor, 0, nullptr, FIntPoint::ZeroValue, CustomRenderPass });
#endif

						CustomRenderPass->OverrideRenderOutput(FCustomRenderPassBase::ERenderOutput::BaseColor);
						CopySceneCaptureComponentToTarget(GraphBuilder, CustomRenderPassSceneTextures, BaseColorSceneTexture, ViewFamily, CustomRenderPassViews);
					}

					if (!SceneCaptureUserData.UserSceneTextureNormal.IsNone())
					{
						bool bFirstRender;
						FRDGTextureRef NormalSceneTexture = SceneTextures.FindOrAddUserSceneTexture(GraphBuilder, 0, SceneCaptureUserData.UserSceneTextureNormal, SceneCaptureUserData.SceneTextureDivisor, bFirstRender, nullptr, CustomRenderPassViews[0].ViewRect);
#if !(UE_BUILD_SHIPPING)
						SceneTextures.UserSceneTextureEvents.Add({ EUserSceneTextureEvent::CustomRenderPass, NAME_None, (uint16)FCustomRenderPassBase::ERenderOutput::Normal, 0, nullptr, FIntPoint::ZeroValue, CustomRenderPass });
#endif

						CustomRenderPass->OverrideRenderOutput(FCustomRenderPassBase::ERenderOutput::Normal);
						CopySceneCaptureComponentToTarget(GraphBuilder, CustomRenderPassSceneTextures, NormalSceneTexture, ViewFamily, CustomRenderPassViews);
					}
				}

				if (!SceneCaptureUserData.UserSceneTextureSceneColor.IsNone())
				{
					bool bFirstRender;
					FRDGTextureRef SceneColorSceneTexture = SceneTextures.FindOrAddUserSceneTexture(GraphBuilder, 0, SceneCaptureUserData.UserSceneTextureSceneColor, SceneCaptureUserData.SceneTextureDivisor, bFirstRender, nullptr, CustomRenderPassViews[0].ViewRect);
#if !(UE_BUILD_SHIPPING)
					SceneTextures.UserSceneTextureEvents.Add({ EUserSceneTextureEvent::CustomRenderPass, NAME_None, (uint16)FCustomRenderPassBase::ERenderOutput::SceneColorAndAlpha, 0, nullptr, FIntPoint::ZeroValue, CustomRenderPass });
#endif

					CustomRenderPass->OverrideRenderOutput(FCustomRenderPassBase::ERenderOutput::SceneColorAndAlpha);
					CopySceneCaptureComponentToTarget(GraphBuilder, CustomRenderPassSceneTextures, SceneColorSceneTexture, ViewFamily, CustomRenderPassViews);
				}

				CustomRenderPass->PostRender(GraphBuilder);

				// Mips are normally generated in UpdateSceneCaptureContentMobile_RenderThread, but that doesn't run when the
				// scene capture runs as a custom render pass.  The function does nothing if the render target doesn't have mips.
				if (CustomRenderPassViews[0].bIsSceneCapture)
				{
					FGenerateMips::Execute(GraphBuilder, ShaderPlatform, CustomRenderPass->GetRenderTargetTexture(), FGenerateMipsParams());
				}
			}

			CustomRenderPass->EndPass(GraphBuilder);

			CustomRenderPassSceneTextures.SetupMode = OriginalSceneTextureSetupMode;
			CustomRenderPassSceneTextures.UniformBuffer = OriginalSceneTextureUniformBuffer;

			// Clear DBuffer produced flags after Custom Render Pass rendering, so they will be cleared when they render again
			CustomRenderPassSceneTextures.DBufferTextures->bDBufferProduced = false;
			CustomRenderPassSceneTextures.DBufferTextures->bDBufferTexArrayProduced = false;

		}
	}

	if (bIsFullDepthPrepassEnabled && !bShadowOnlyTimeslice)
	{
		RenderFullDepthPrepass(GraphBuilder, Views, SceneTextures, InstanceCullingManager);

		if (!bRequiresSceneDepthAux)
		{
			AddResolveSceneDepthPass(GraphBuilder, Views, SceneTextures.Depth);
		}

		SceneTextures.SetupMode = ESceneTextureSetupMode::SceneDepth | ESceneTextureSetupMode::SceneVelocity;
		SceneTextures.UniformBuffer = CreateSceneTextureUniformBuffer(GraphBuilder, &SceneTextures, SceneTextures.SetupMode);
	}

	if (bRendererOutputFinalSceneColor)
	{
		if (bRenderShadowsAfterPrepass)
		{
			// Kick async DF shadows to run concurrently with shadow depths
			// Note: this is a no-op if async DF shadows is disabled
			BeginAsyncDistanceFieldShadowProjections(GraphBuilder, SceneTextures, InitViewTaskDatas.DynamicShadows);

			// Render shadows after the prepass so we can overap async compute work with shadows
			RenderShadowDepthMaps(GraphBuilder, nullptr, InstanceCullingManager, ExternalAccessQueue);
			GraphBuilder.AddDispatchHint();
			ExternalAccessQueue.Submit(GraphBuilder);
		}
	}

	if (bIsFullDepthPrepassEnabled)
	{
		// When renderer is in ERendererOutput::DepthPrepassOnly mode, InitViews() decides that nothing requests the HZB
		if (FrameConfiguration->HZBDepthDecision.ShouldRenderHZB())
		{
			RenderHZB(GraphBuilder, SceneTextures.Depth.Resolve);
		}

		if (HeightFogRenderer.ShouldRenderMobileVolumetricFog() && bRendererOutputFinalSceneColor)
		{
			// Fog gets no Lumen GI on mobile, so it keeps distance field sky occlusion.
			HeightFogRenderer.ComputeVolumetricFog(GraphBuilder, SceneTextures, VisibleLightInfos, VirtualShadowMapArray, /*bAnyViewHasGIMethodSupportingDFAO*/ true);
		}

		// When renderer is in ERendererOutput::DepthPrepassOnly mode, bRequiresAmbientOcclusionPass is set to false in InitViews()
		// Render SSAO after base pass when possible, for GBuffer access. AsyncCompute is suspposed to run with a BasePass
		if (bRendererOutputFinalSceneColor && FrameConfiguration->bAmbientOcclusionBeforeMainPass)
		{
			BasePassTextures.AmbientOcclusionTexture = RenderAmbientOcclusion(GraphBuilder, SceneTextures, GetMobileGBufferAccess(FrameConfiguration->GBufferStorage, /* bAfterBasePass */ false));
		}

		// The mobile scene textures have no screen space AO texture to modulate, so this doesn't render. It runs before the base pass, so it
		// mustn't render just to answer the DistanceField.AO endpoint either: the GBuffer normals it reads aren't written yet.
		if (FrameConfiguration->bEnableDistanceFieldAO && (!bDeferredShading || !FrameConfiguration->bRequiresMultiPass) && SceneTextures.ScreenSpaceAO)
		{
			TArray<FRDGTextureRef> DynamicBentNormalAOTextures;
			const float OcclusionMaxDistance = ReflectionExtension.GetSkyLightOcclusionMaxDistance(DistanceFieldExtension.GetDefaultMaxDistanceFieldOcclusionDistance());
			DistanceFieldRenderer.RenderDistanceFieldLighting(GraphBuilder, SceneTextures, FDistanceFieldAOParameters(OcclusionMaxDistance), DynamicBentNormalAOTextures, false, true);
		}

		// When renderer is in ERendererOutput::DepthPrepassOnly mode, bRequiresShadowProjections is set to false in InitViews()
		if (FrameConfiguration->bRequiresShadowProjections)
		{
			RDG_CSV_STAT_EXCLUSIVE_SCOPE(GraphBuilder, RenderMobileShadowProjections);
			RDG_EVENT_SCOPE_STAT(GraphBuilder, ShadowProjection, "ShadowProjection");

			BasePassTextures.ScreenSpaceShadowMaskTexture = RenderMobileShadowProjections(GraphBuilder, SceneTextures.Config.Extent, bIsMobileMultiView);
			// In mobile deferred we always render screen space shadows after the base pass
			// TODO: ContactShadows do not work with deferred shading single pass
			if (!bDeferredShading)
			{
				RenderMobileScreenSpaceShadows(GraphBuilder, SceneTextures.Config.Extent, BasePassTextures.ScreenSpaceShadowMaskTexture);
			}
		}

		if (bRendererOutputFinalSceneColor)
		{
			if (bRequiresDBufferDecals)
			{
				// DBufferTextures may already have been created for Custom Render Passes above
				if (!BasePassTextures.DBufferTextures.DBufferA && !BasePassTextures.DBufferTextures.DBufferATexArray)
				{
					BasePassTextures.DBufferTextures = CreateDBufferTextures(GraphBuilder, SceneTextures.Config.Extent, ShaderPlatform, bIsMobileMultiView);
				}
				RenderDBuffer(GraphBuilder, Views, SceneTextures, BasePassTextures.DBufferTextures);
			}
		}

		// Render half res local fog volume here
		for (FViewInfo& View : Views)
		{
			if (View.LocalFogVolumeViewData.bUseHalfResLocalFogVolume)
			{
				RenderLocalFogVolumeHalfResMobile(GraphBuilder, View);
			}
		}
	}

	for (FSceneViewExtensionRef& ViewExtension : ViewFamily.ViewExtensions)
	{
		ViewExtension->PreRenderBasePass_RenderThread(GraphBuilder, bIsFullDepthPrepassEnabled /*bDepthBufferIsPopulated*/);
	}

	if (bRendererOutputFinalSceneColor)
	{
#if WITH_EDITOR
		if (ViewFamily.EngineShowFlags.As<FPrimitiveShowFlags>().Wireframe)
		{
			// Wireframe swaps the base-pass RT0 to EditorPrimitiveColor and depth to EditorPrimitiveDepth, leaving SceneTextures.Color, SceneTextures.Depth.Target unwritten; the editor-primitive composite still samples them, so clear it explicitly
			const FLinearColor SceneColorClearValue(MainView->BackgroundColor.R, MainView->BackgroundColor.G, MainView->BackgroundColor.B, 1.0f);
			AddClearRenderTargetPass(GraphBuilder, SceneTextures.Color.Target, SceneColorClearValue);
			AddClearDepthStencilPass(GraphBuilder, SceneTextures.Depth.Target, ERenderTargetLoadAction::EClear, ERenderTargetLoadAction::EClear);
		}
#endif

		if (bDeferredShading)
		{
			if (FrameConfiguration->bRequiresMultiPass)
			{
				RenderDeferredMultiPass(GraphBuilder, SceneTextures, SortedLightSet, BasePassTextures, InstanceCullingManager, InitViewTaskDatas.LumenFrameTemporaries);
			}
			else
			{
				RenderDeferredSinglePass(GraphBuilder, SceneTextures, SortedLightSet, BasePassTextures, InstanceCullingManager);
			}
		}
		else
		{
			RenderForward(GraphBuilder, ViewFamilyTexture, SceneTextures, BasePassTextures, InstanceCullingManager);
		}

		if (bDoOcclusionQueries && !bIsFullDepthPrepassEnabled)
		{
			EndOcclusionScope(GraphBuilder, Views);
		    FenceOcclusionTests(GraphBuilder);
		}

		SceneTextures.SetupMode = ESceneTextureSetupMode::All;
		SceneTextures.UniformBuffer = CreateSceneTextureUniformBuffer(GraphBuilder, &SceneTextures, SceneTextures.SetupMode);

		if (bShouldRenderVelocities)
		{
			// Render the velocities of movable objects
			const EDepthDrawingMode EarlyZPassMode = Scene ? Scene->GetEarlyZPassMode() : DDM_None;
			const bool bForceVelocity = false;
			if (EarlyZPassMode != DDM_AllOpaqueNoVelocity)
			{
				FVelocityRendering::Render(GraphBuilder, *Scene, Views, SceneTextures, EVelocityPass::Opaque, bForceVelocity);
			}

			FVelocityRendering::Render(GraphBuilder, *Scene, Views, SceneTextures, EVelocityPass::Translucent, bForceVelocity);

			SceneTextures.SetupMode = ESceneTextureSetupMode::All;
			SceneTextures.UniformBuffer = CreateSceneTextureUniformBuffer(GraphBuilder, &SceneTextures, SceneTextures.SetupMode);
		}

		if (!(bDeferredShading && FrameConfiguration->bRequiresMultiPass))
		{
			FRendererModule& RendererModule = static_cast<FRendererModule&>(GetRendererModule());
			RendererModule.RenderPostOpaqueExtensions(GraphBuilder, Views, SceneTextures);
			
			RenderOpaqueFX(GraphBuilder, *this, GetSceneViews(), GetSceneUniforms(), FXSystem, SceneTextures.UniformBuffer);
		}

		if (Views[0].IsRuntimeReflectionCapture())
		{
			// Needs to run before CopySceneCaptureComponentToTarget, as it disables the scene color copy that occurs there,
			// if a post pass has already handled copying to the final output.
			AddRuntimeReflectionCapturePostPass(GraphBuilder, ViewFamily, ViewFamilyTexture, ViewFamilyDepthTexture, Views);
		}

		CopySceneCaptureComponentToTarget(GraphBuilder, SceneTextures, ViewFamilyTexture, ViewFamilyDepthTexture, ViewFamily, Views);

		// After the main pass: without a full depth prepass, scene depth is only complete once the base pass has written it.
		UE::Renderer::DebugViewModes::RespondToEndpointRequests(GraphBuilder, *this, SceneTextures, {}, /*bHasRayTracedOverlay=*/false);

		UE::Renderer::CSMOverlay::RespondToEndpointRequests(GraphBuilder, *this, SceneTextures);

		if (ViewFamily.bResolveScene)
		{
			if (bRenderToSceneColor && !bTonemapSubpassInline)
			{
				// Finish rendering for each view, or the full stereo buffer if enabled
				{
					RDG_EVENT_SCOPE_STAT(GraphBuilder, Postprocessing, "PostProcessing");
					SCOPE_CYCLE_COUNTER(STAT_FinishRenderViewTargetTime);

					FMobilePostProcessingInputs PostProcessingInputs;
					PostProcessingInputs.ViewFamilyTexture = ViewFamilyTexture;
					PostProcessingInputs.ViewFamilyDepthTexture = ViewFamilyDepthTexture;
					PostProcessingInputs.SceneTextures = CreateSceneTextureUniformBuffer(GraphBuilder, &SceneTextures, ESceneTextureSetupMode::All);

					for (int32 ViewExt = 0; ViewExt < ViewFamily.ViewExtensions.Num(); ++ViewExt)
					{
						for (int32 ViewIndex = 0; ViewIndex < ViewFamily.Views.Num(); ++ViewIndex)
						{
							FViewInfo& View = Views[ViewIndex];
							RDG_GPU_MASK_SCOPE(GraphBuilder, View.GPUMask);
							ViewFamily.ViewExtensions[ViewExt]->PrePostProcessPassMobile_RenderThread(GraphBuilder, View, PostProcessingInputs);
						}
					}

					for (int32 ViewIndex = 0; ViewIndex < Views.Num(); ViewIndex++)
					{
						if (Views[ViewIndex].ShouldRenderView())
						{
							RDG_EVENT_SCOPE_CONDITIONAL(GraphBuilder, Views.Num() > 1, "View%d", ViewIndex);
							if (bTonemapSubpass)
							{
								AddMobileCustomResolvePass(GraphBuilder, Views[ViewIndex], SceneTextures, ViewFamilyTexture);
							}
							else
							{
								AddMobilePostProcessingPasses(GraphBuilder, *this, Scene, Views[ViewIndex], ViewIndex, GetSceneUniforms(), PostProcessingInputs, InstanceCullingManager);
							}
						}
					}
				}
			}

			if (ViewFamilyTexture)
			{
				GVRSImageManager.DrawDebugPreview(GraphBuilder, ViewFamily, ViewFamilyTexture);
			}
		}
	}
	else // !bRendererOutputFinalSceneColor
	{
		// We need to call the GPU sort manager to reset the indirect draw buffers, etc, that were used in the depth only pass
		for (FGPUSortManager* GPUSortManager : FGPUSortManagerSceneExtension::GetManagers(Scene, FXSystem))
		{
			GPUSortManager->OnPostRenderOpaque(GraphBuilder);
		}
	}

	UE::RenderScene::GetPostRenderDelegate().Broadcast(GraphBuilder);
	GetSceneExtensionsRenderers().PostRender(GraphBuilder);

	if (bUseVirtualTexturing)
	{
		VirtualTexture::RespondToEndpointRequests(GraphBuilder, Views);
		VirtualTexture::EndFeedback(GraphBuilder);
	}

	if (bRendererOutputFinalSceneColor && FrameConfiguration->HZBDepthDecision.ShouldRenderHZB() && !FrameConfiguration->bRequiresMultiPass)
	{
		RenderHZB(GraphBuilder, SceneTextures.Depth.Resolve);
	}

	if (InitViewTaskDatas.LumenFrameTemporaries)
	{
		LumenRenderer->FinishGatheringSurfaceCacheFeedback(GraphBuilder, Views[0], *InitViewTaskDatas.LumenFrameTemporaries, SceneTextures);
	}

	OnRenderFinish(GraphBuilder, ViewFamilyTexture);

	QueueSceneTextureExtractions(GraphBuilder, SceneTextures);

	// Release the view's previous frame histories so that their memory can be reused at the graph's execution. Mirrors FDeferredShadingSceneRenderer::Render
	for (int32 ViewIndex = 0; ViewIndex < Views.Num(); ViewIndex++)
	{
		Views[ViewIndex].PrevViewInfo = FPreviousViewInfo();
	}

	if (Scene->InstanceCullingOcclusionQueryRenderer)
	{
		Scene->InstanceCullingOcclusionQueryRenderer->EndFrame(GraphBuilder);
	}
}

BEGIN_SHADER_PARAMETER_STRUCT(FMotionVectorPassParameters, )
	SHADER_PARAMETER_STRUCT_INCLUDE(FViewShaderParameters, View)
	SHADER_PARAMETER_RDG_UNIFORM_BUFFER(FSceneTextureUniformParameters, SceneTextures)
	SHADER_PARAMETER_STRUCT_INCLUDE(FInstanceCullingDrawParams, InstanceCullingDrawParams)
	RENDER_TARGET_BINDING_SLOTS()
END_SHADER_PARAMETER_STRUCT()

void FMobileSceneRenderer::RenderStereoMotionVectors(FRDGBuilder& GraphBuilder, FViewInfo& View, const FSceneTextures& SceneTextures, FInstanceCullingManager& InstanceCullingManager)
{
	SCOPED_NAMED_EVENT(RenderStereoMotionVectors, FColor::Magenta);

	check(PlatformSupportsOpenXRMotionVectors(View.GetShaderPlatform()));

	bool bClearedRTs = false;
	if (View.ShouldRenderView())
	{
		constexpr int32 TotalMotionVectorPasses = 2;
		for (int32 PassIndex = 0; PassIndex < TotalMotionVectorPasses; ++PassIndex)
		{
			const EVelocityPass VelocityPass = PassIndex == 0 ? EVelocityPass::Opaque : EVelocityPass::Translucent;
			const EMeshPass::Type MeshPass = GetMeshPassFromVelocityPass(VelocityPass);
			FParallelMeshDrawCommandPass* ParallelMeshPass = View.ParallelMeshDrawCommandPasses[MeshPass];

			if (!ParallelMeshPass || !ParallelMeshPass->HasAnyDraw())
			{
				continue;
			}

			View.BeginRenderView();

			FRenderTargetBindingSlots MotionVectorRenderTargets;
			const ERenderTargetLoadAction LoadAction = bClearedRTs ? ERenderTargetLoadAction::ELoad : ERenderTargetLoadAction::EClear;
			MotionVectorRenderTargets[0] = FRenderTargetBinding(SceneTextures.StereoMotionVectors, LoadAction);
			MotionVectorRenderTargets.DepthStencil = FDepthStencilBinding(SceneTextures.StereoMotionVectorDepth, LoadAction, FExclusiveDepthStencil::DepthWrite_StencilWrite);

			// If the main view isn't multiview but the app is, need to render as a single-view multiview due to shaders
			MotionVectorRenderTargets.MultiViewCount = View.bIsMobileMultiViewEnabled ? 2 : (View.Aspects.IsMobileMultiViewEnabled() ? 1 : 0);

			MotionVectorRenderTargets.SubpassHint = ESubpassHint::None;
			bClearedRTs = true;

			FMotionVectorPassParameters* PassParameters = GraphBuilder.AllocParameters<FMotionVectorPassParameters>();
			PassParameters->View = View.GetShaderParameters();
			PassParameters->SceneTextures = SceneTextures.UniformBuffer;
			PassParameters->RenderTargets = MotionVectorRenderTargets;

			BuildMeshRenderingCommands(GraphBuilder, MeshPass, View, Scene->GPUScene, InstanceCullingManager, PassParameters->InstanceCullingDrawParams);

			// Always use full resolution velocity buffer
			const FIntPoint VelocityBufferSize = SceneTextures.StereoMotionVectors->Desc.Extent;

			GraphBuilder.AddPass(
				RDG_EVENT_NAME("StereoMotionVectors"),
				PassParameters,
				ERDGPassFlags::Raster | ERDGPassFlags::NeverMerge,
				[PassParameters, MeshPass, &View, VelocityBufferSize](FRDGAsyncTask, FRHICommandList& RHICmdList)
			{
				CSV_SCOPED_TIMING_STAT_EXCLUSIVE(RenderStereoMotionVectors);
				SCOPED_DRAW_EVENT(RHICmdList, RenderStereoMotionVectors);
				SCOPE_CYCLE_COUNTER(STAT_BasePassDrawTime);
				SCOPED_GPU_MASK(RHICmdList, View.GPUMask);

				if (auto* Pass = View.ParallelMeshDrawCommandPasses[MeshPass])
				{
					RHICmdList.SetViewport(0.0f, 0.0f, 0.0f, VelocityBufferSize.X, VelocityBufferSize.Y, 1.0f);
					
					Pass->Draw(RHICmdList, &PassParameters->InstanceCullingDrawParams);
				}
			});
		}
	}
}

bool FMobileSceneRenderer::HasStereoMotionVectorRenderTargets(const FSceneTextures& SceneTextures)
{
	if (SceneTextures.StereoMotionVectors != nullptr && SceneTextures.StereoMotionVectorDepth != nullptr)
	{
		return true;
	}
	return false;
}

FRenderTargetBindingSlots FMobileSceneRenderer::InitRenderTargetBindings_Forward(FRDGTextureRef ViewFamilyTexture, FSceneTextures& SceneTextures)
{
	FRDGTextureRef SceneColor = nullptr;
	FRDGTextureRef SceneColorResolve = nullptr;
	FRDGTextureRef SceneDepth = nullptr;
	FRDGTextureRef SceneDepthResolve = nullptr;

	// Verify using both MSAA sample count AND the scene color surface sample count, since on GLES you can't have MSAA color targets,
	// so the color target would be created without MSAA, and MSAA is achieved through magical means (the framebuffer, being MSAA,
	// tells the GPU "execute this renderpass as MSAA, and when you're done, automatically resolve and copy into this non-MSAA texture").
	bool bMobileMSAA = NumMSAASamples > 1;

	if (!bRenderToSceneColor)
	{
		if (bMobileMSAA)
		{
			SceneColor = SceneTextures.Color.Target;
			SceneColorResolve = ViewFamilyTexture;
		}
		else
		{
			SceneColor = ViewFamilyTexture;
		}
	}
	else
	{
		SceneColor = SceneTextures.Color.Target;
		SceneColorResolve = bMobileMSAA ? SceneTextures.Color.Resolve : nullptr;
	}
	SceneDepth = SceneTextures.Depth.Target;
	SceneDepthResolve = GRHISupportsDepthStencilResolve && bMobileMSAA && SceneTextures.Depth.IsSeparate() ? SceneTextures.Depth.Resolve : nullptr;
	
	FRenderTargetBindingSlots BasePassRenderTargets;
	BasePassRenderTargets[0] = FRenderTargetBinding(SceneColor, SceneColorResolve, ERenderTargetLoadAction::EClear);
	if (bRequiresSceneDepthAux)
	{
		BasePassRenderTargets[1] = FRenderTargetBinding(SceneTextures.DepthAux.Target, SceneTextures.DepthAux.Resolve, ERenderTargetLoadAction::EClear);
	}
		
	if (bTonemapSubpassInline)
	{
		// DepthAux is not used with tonemap subpass, since there are no post-processing passes
		// Backbuffer surface provided as a second render target instead of resolve target.
		BasePassRenderTargets[0].SetResolveTexture(nullptr);
		BasePassRenderTargets[1] = FRenderTargetBinding(ViewFamilyTexture, nullptr, ERenderTargetLoadAction::EClear);
	}
	
	const ERenderTargetLoadAction DepthStencilLoadAction = bIsFullDepthPrepassEnabled ? ERenderTargetLoadAction::ELoad : ERenderTargetLoadAction::EClear;
	BasePassRenderTargets.DepthStencil = FDepthStencilBinding(SceneDepth, SceneDepthResolve, DepthStencilLoadAction, DepthStencilLoadAction, Scene->GetDefaultBasePassDepthStencilAccess());
	BasePassRenderTargets.SubpassHint = ESubpassHint::None;
	BasePassRenderTargets.NumOcclusionQueries = 0u;

#if WITH_EDITOR
	if (ViewFamily.EngineShowFlags.As<FPrimitiveShowFlags>().Wireframe)
	{
		BasePassRenderTargets[0].SetTexture(SceneTextures.EditorPrimitiveColor);
		BasePassRenderTargets[0].SetResolveTexture(nullptr);
		BasePassRenderTargets.DepthStencil.SetTexture(SceneTextures.EditorPrimitiveDepth);
		BasePassRenderTargets.DepthStencil.SetResolveTexture(nullptr);
	}
#endif

	return BasePassRenderTargets;
}

void FMobileSceneRenderer::RenderForward(FRDGBuilder& GraphBuilder, FRDGTextureRef ViewFamilyTexture, FSceneTextures& SceneTextures, FMobileBasePassTextures& BasePassTextures, FInstanceCullingManager& InstanceCullingManager)
{
	const FViewInfo& MainView = Views[0];

	GVRSImageManager.PrepareImageBasedVRS(GraphBuilder, ViewFamily, SceneTextures);
	FRDGTextureRef NewShadingRateTarget = GVRSImageManager.GetVariableRateShadingImage(GraphBuilder, MainView, FVariableRateShadingImageManager::EVRSPassType::BasePass);

	FRenderTargetBindingSlots BasePassRenderTargets = InitRenderTargetBindings_Forward(ViewFamilyTexture, SceneTextures);
	BasePassRenderTargets.ShadingRateTexture = (!MainView.bIsSceneCapture && !MainView.bIsReflectionCapture && (NewShadingRateTarget != nullptr)) ? NewShadingRateTarget : nullptr;

	//if the scenecolor isn't multiview but the app is, need to render as a single-view multiview due to shaders
	BasePassRenderTargets.MultiViewCount = (MainView.bIsMobileMultiViewEnabled) ? 2 : (MainView.Aspects.IsMobileMultiViewEnabled() ? 1 : 0);

	const FRDGSystemTextures& SystemTextures = FRDGSystemTextures::Get(GraphBuilder);

	FRenderViewContextArray RenderViews;
	GetRenderViews(Views, RenderViews);

	bool bDoOcclusionQueries = !bIsFullDepthPrepassEnabled && DoOcclusionQueries(ViewFamily);
	FViewOcclusionQueriesPerView QueriesPerView;
	if (bDoOcclusionQueries)
	{
		AllocateOcclusionTests(Scene, QueriesPerView, Views, VisibleLightInfos);
		bDoOcclusionQueries = (QueriesPerView.Num() > 0);
	}

	for (FRenderViewContext& ViewContext : RenderViews)
	{
		FViewInfo& View = *ViewContext.ViewInfo;

		SCOPED_GPU_MASK(GraphBuilder.RHICmdList, !View.IsInstancedStereo() ? View.GPUMask : (View.GPUMask | View.GetInstancedView()->GPUMask));
		SCOPED_CONDITIONAL_DRAW_EVENTF(GraphBuilder.RHICmdList, EventView, RenderViews.Num() > 1, TEXT("View%d"), ViewContext.ViewIndex);

		if (View.Family->EngineShowFlags.As<FPostProcessShowFlags>().StereoMotionVectors
			&& HasStereoMotionVectorRenderTargets(SceneTextures) 
			&& !View.bIsSceneCapture && !View.bIsReflectionCapture)
		{
			RenderStereoMotionVectors(GraphBuilder, View, SceneTextures, InstanceCullingManager);
		}

		if (!ViewContext.bIsFirstView)
		{
			BasePassRenderTargets[0].SetLoadAction(ERenderTargetLoadAction::ELoad);
			if (bRequiresSceneDepthAux)
			{
				BasePassRenderTargets[1].SetLoadAction(ERenderTargetLoadAction::ELoad);
			}
			BasePassRenderTargets.DepthStencil.SetDepthLoadAction(ERenderTargetLoadAction::ELoad);
			BasePassRenderTargets.DepthStencil.SetStencilLoadAction(ERenderTargetLoadAction::ELoad);
			BasePassRenderTargets.DepthStencil.SetDepthStencilAccess(Scene->GetDefaultBasePassDepthStencilAccess());
		}

		View.BeginRenderView();

		UpdateDirectionalLightUniformBuffers(GraphBuilder, View);
			
		ESceneTextureSetupMode SetupMode = (bIsFullDepthPrepassEnabled ? ESceneTextureSetupMode::SceneDepth : ESceneTextureSetupMode::None) | ESceneTextureSetupMode::CustomDepth;
		FMobileRenderPassParameters* PassParameters = GraphBuilder.AllocParameters<FMobileRenderPassParameters>();
		PassParameters->View = View.GetShaderParameters();
		PassParameters->MobileBasePass = CreateMobileBasePassUniformBuffer(GraphBuilder, View, EMobileBasePass::Opaque, SetupMode, BasePassTextures);
		PassParameters->RenderTargets = BasePassRenderTargets;
		PassParameters->LocalFogVolume = View.LocalFogVolumeViewData.UniformBuffer;
		PassParameters->LocalFogVolumeTileDrawIndirectBuffer = View.LocalFogVolumeViewData.GPUTileDrawIndirectBuffer;
		PassParameters->LocalFogVolumeTileDataTexture = View.LocalFogVolumeViewData.TileDataTextureArraySRV;
		PassParameters->LocalFogVolumeTileDataBuffer = View.LocalFogVolumeViewData.GPUTileDataBufferSRV;
		PassParameters->HalfResLocalFogVolumeViewSRV = View.LocalFogVolumeViewData.HalfResLocalFogVolumeViewSRV;
		PassParameters->HalfResLocalFogVolumeDepthSRV = View.LocalFogVolumeViewData.HalfResLocalFogVolumeDepthSRV;

		FViewOcclusionQueries* ViewQueries = bDoOcclusionQueries ? &QueriesPerView[ViewContext.ViewIndex] : nullptr;
		
		// Split if we need to render translucency in a separate render pass
		if (FrameConfiguration->bRequiresMultiPass)
		{
			RenderForwardMultiPass(GraphBuilder, PassParameters, ViewContext, SceneTextures, InstanceCullingManager, ViewQueries);
		}
		else
		{
			RenderForwardSinglePass(GraphBuilder, PassParameters, ViewContext, SceneTextures, InstanceCullingManager, ViewQueries);
		}
	}
	
	if (ViewFamily.EngineShowFlags.As<FPostProcessShowFlags>().AlphaInvert)
	{
		AlphaInvert::AddAlphaInvertPass(GraphBuilder, MainView, SceneTextures);
	}
}

void FMobileSceneRenderer::RenderForwardSinglePass(FRDGBuilder& GraphBuilder, FMobileRenderPassParameters* PassParameters, FRenderViewContext& ViewContext, FSceneTextures& SceneTextures, FInstanceCullingManager& InstanceCullingManager, FViewOcclusionQueries* ViewOcclusionQueries)
{
	struct FForwardSinglePassParameterCollection
	{
		FInstanceCullingDrawParams DepthPassInstanceCullingDrawParams;
		FInstanceCullingDrawParams SkyPassInstanceCullingDrawParams;
		FInstanceCullingDrawParams MeshDecalSceneColorInstanceCullingDrawParams;
		FInstanceCullingDrawParams TranslucencyInstanceCullingDrawParams;
	};
	auto ParameterCollection = GraphBuilder.AllocParameters<FForwardSinglePassParameterCollection>();

	FViewInfo& View = *ViewContext.ViewInfo;
	PassParameters->MobileFog = CreateMobileFogUniformBuffer(GraphBuilder, View, bIsFullDepthPrepassEnabled ? ESceneTextureSetupMode::SceneDepth : ESceneTextureSetupMode::None);
	if (!bIsFullDepthPrepassEnabled)
	{
		BuildMeshRenderingCommands(GraphBuilder, EMeshPass::DepthPass, View, Scene->GPUScene, InstanceCullingManager, ParameterCollection->DepthPassInstanceCullingDrawParams);
	}
	BuildMeshRenderingCommands(GraphBuilder, EMeshPass::BasePass, View, Scene->GPUScene, InstanceCullingManager, PassParameters->InstanceCullingDrawParams);
	BuildMeshRenderingCommands(GraphBuilder, EMeshPass::SkyPass, View, Scene->GPUScene, InstanceCullingManager, ParameterCollection->SkyPassInstanceCullingDrawParams);
	BuildMeshRenderingCommands(GraphBuilder, EMeshPass::MeshDecal_SceneColor, View, Scene->GPUScene, InstanceCullingManager, ParameterCollection->MeshDecalSceneColorInstanceCullingDrawParams);
	BuildMeshRenderingCommands(GraphBuilder, StandardTranslucencyMeshPass, View, Scene->GPUScene, InstanceCullingManager, ParameterCollection->TranslucencyInstanceCullingDrawParams);

	if (bTonemapSubpassInline)
	{
		// tonemapping LUT pass before we start main render pass. The texture is needed by the custom resolve pass which does tonemapping
		PassParameters->ColorGradingLUT = AddCombineLUTPass(GraphBuilder, *ViewContext.ViewInfo);
	}
		
	PassParameters->RenderTargets.SubpassHint = bTonemapSubpassInline ? ESubpassHint::CustomResolveSubpass : ESubpassHint::DepthReadSubpass;
	const bool bDoOcclusionQueries = (ViewOcclusionQueries != nullptr);
	const int32 NumOcclusionQueries = bDoOcclusionQueries ? ComputeNumOcclusionQueriesToBatch() : 0u;
	const bool bVulkanAdrenoOcclusionMode = bAdrenoOcclusionMode && IsVulkanPlatform(ShaderPlatform);
	const bool bDoOcclusionInMainPass = bDoOcclusionQueries && !bVulkanAdrenoOcclusionMode;
	PassParameters->OcclusionFeedback = CreateMobileOcclusionFeedbackUAV(GraphBuilder, View, bDoOcclusionInMainPass ? ViewOcclusionQueries : nullptr);
	PassParameters->RenderTargets.NumOcclusionQueries = bVulkanAdrenoOcclusionMode ? 0u : NumOcclusionQueries;
	const bool bRenderTranslucency = ShouldRenderMobileTranslucency(View, StandardTranslucencyPass, Views);
	
	GraphBuilder.AddPass(
		RDG_EVENT_NAME("SceneColorRendering"),
		PassParameters,
		// the second view pass should not be merged with the first view pass on mobile since the subpass would not work properly.
		ERDGPassFlags::Raster | ERDGPassFlags::NeverMerge,
		[this, PassParameters, ParameterCollection, ViewContext, bDoOcclusionInMainPass, bRenderTranslucency, &SceneTextures, ViewQueries = bDoOcclusionInMainPass ? MoveTemp(*ViewOcclusionQueries) : FViewOcclusionQueries()](FRHICommandList& RHICmdList)
	{
		FViewInfo& View = *ViewContext.ViewInfo;
			
		if (GIsEditor && !View.bIsSceneCapture && ViewContext.bIsFirstView)
		{
			DrawClearQuad(RHICmdList, View.BackgroundColor);
		}

		// Depth pre-pass
		RenderMaskedPrePass(RHICmdList, View, &ParameterCollection->DepthPassInstanceCullingDrawParams);
		// Opaque and masked
		RenderMobileBasePass(RHICmdList, View, &PassParameters->InstanceCullingDrawParams, &ParameterCollection->SkyPassInstanceCullingDrawParams);

		PostRenderBasePass(RHICmdList, View);
		// scene depth is read only and can be fetched
		RHICmdList.NextSubpass();
		RenderDecals(RHICmdList, View, EDecalRenderTargetMode::SceneColor, &ParameterCollection->MeshDecalSceneColorInstanceCullingDrawParams);
		RenderModulatedShadowProjections(RHICmdList, ViewContext.ViewIndex, View);
		if (GMaxRHIShaderPlatform != SP_METAL_SIM)
		{
			GetSceneExtensionRenderer<FHeightFogSceneRenderer>().RenderFog(RHICmdList, View, PassParameters->InstanceCullingDrawParams.Scene);
		}

		if (bRenderTranslucency)
		{
			RenderTranslucency(RHICmdList, View, StandardTranslucencyMeshPass, &ParameterCollection->TranslucencyInstanceCullingDrawParams);
		}
		
#if UE_ENABLE_DEBUG_DRAWING
		if ((!IsMobileHDR() || bTonemapSubpass) && IsDebugPrimitivePassEnabled(View))
		{
			// Draw debug primitives after translucency for LDR as we do not have a post processing pass
			RenderMobileDebugPrimitives(RHICmdList, View);
		}
#endif

		if (bDoOcclusionInMainPass)
		{
			RenderOcclusion(RHICmdList, View, ViewQueries, PassParameters->OcclusionFeedback);
		}

		// Pre-tonemap before MSAA resolve (iOS only)
		PreTonemapMSAA(RHICmdList, SceneTextures);
		if (bTonemapSubpassInline)
		{
			RHICmdList.NextSubpass();
			RenderMobileCustomResolve(RHICmdList, View, NumMSAASamples, SceneTextures);
		}
	});

	RenderMobileDebugViewMode(GraphBuilder, View, SceneTextures, InstanceCullingManager, MakeMobileDebugViewPassInputs(PassParameters->View, PassParameters->RenderTargets));

#if UE_ENABLE_DEBUG_DRAWING
	if (ViewFamily.EngineShowFlags.As<FVisualizeInstanceOcclusionQueriesShowFlags>().Enabled && Scene->InstanceCullingOcclusionQueryRenderer)
	{
		Scene->InstanceCullingOcclusionQueryRenderer->RenderDebug(GraphBuilder, Scene->GPUScene, View, View, View.ViewRect, SceneTextures.Color.Resolve, nullptr);
	}
#endif
	
	// resolve MSAA depth
	if (!GRHISupportsDepthStencilResolve && !bIsFullDepthPrepassEnabled)
	{
		AddResolveSceneDepthPass(GraphBuilder, *ViewContext.ViewInfo, SceneTextures.Depth);
	}

	if (bDoOcclusionQueries && bVulkanAdrenoOcclusionMode)
	{
		FMobileOcclusionPassParameters* OcclusionPassParams = GraphBuilder.AllocParameters<FMobileOcclusionPassParameters>();
		OcclusionPassParams->View = PassParameters->View;
		OcclusionPassParams->OcclusionFeedback = CreateMobileOcclusionFeedbackUAV(GraphBuilder, View, ViewOcclusionQueries);
		OcclusionPassParams->RenderTargets.DepthStencil = FDepthStencilBinding(SceneTextures.Depth.Resolve, ERenderTargetLoadAction::ELoad, FExclusiveDepthStencil::DepthRead_StencilNop);
		OcclusionPassParams->RenderTargets.MultiViewCount = PassParameters->RenderTargets.MultiViewCount;
		OcclusionPassParams->RenderTargets.NumOcclusionQueries = NumOcclusionQueries;
		if (GAdrenoOcclusionUseFDM.GetValueOnRenderThread())
		{
			OcclusionPassParams->RenderTargets.ShadingRateTexture = PassParameters->RenderTargets.ShadingRateTexture;
		}

		GraphBuilder.AddPass(
			RDG_EVENT_NAME("VulkanAdrenoOcclusion"),
			OcclusionPassParams,
			// The occlusion pass needs to be unique to be optimized properly by the driver, don't merge it.
			// This pass has no observable outputs on the RenderGraph, so it needs to be marked as NeverCull.
			ERDGPassFlags::Raster | ERDGPassFlags::NeverMerge | ERDGPassFlags::NeverCull,
			[this, OcclusionPassParams, ViewContext, ViewQueries = MoveTemp(*ViewOcclusionQueries)](FRHICommandListImmediate& RHICmdList)
		{
			FViewInfo& View = *ViewContext.ViewInfo;
			RenderOcclusion(RHICmdList, View, ViewQueries, OcclusionPassParams->OcclusionFeedback);
		});
	}
}

void FMobileSceneRenderer::RenderForwardMultiPass(FRDGBuilder& GraphBuilder, FMobileRenderPassParameters* PassParameters, FRenderViewContext& ViewContext, FSceneTextures& SceneTextures, FInstanceCullingManager& InstanceCullingManager, FViewOcclusionQueries* ViewOcclusionQueries)
{
	struct FForwardFirstPassParameterCollection
	{
		FInstanceCullingDrawParams DepthPassInstanceCullingDrawParams;
		FInstanceCullingDrawParams SkyPassInstanceCullingDrawParams;
	};
	auto ParameterCollection = GraphBuilder.AllocParameters<FForwardFirstPassParameterCollection>();

	FViewInfo& View = *ViewContext.ViewInfo;
	if (!bIsFullDepthPrepassEnabled)
	{
		BuildMeshRenderingCommands(GraphBuilder, EMeshPass::DepthPass, View, Scene->GPUScene, InstanceCullingManager, ParameterCollection->DepthPassInstanceCullingDrawParams);
	}
	BuildMeshRenderingCommands(GraphBuilder, EMeshPass::BasePass, View, Scene->GPUScene, InstanceCullingManager, PassParameters->InstanceCullingDrawParams);
	BuildMeshRenderingCommands(GraphBuilder, EMeshPass::SkyPass, View, Scene->GPUScene, InstanceCullingManager, ParameterCollection->SkyPassInstanceCullingDrawParams);

	GraphBuilder.AddPass(
		RDG_EVENT_NAME("SceneColorRendering"),
		PassParameters,
		ERDGPassFlags::Raster,
		[this, PassParameters, ParameterCollection, ViewContext, &SceneTextures](FRHICommandList& RHICmdList)
	{
		FViewInfo& View = *ViewContext.ViewInfo;
			
		if (GIsEditor && !View.bIsSceneCapture && ViewContext.bIsFirstView)
		{
			DrawClearQuad(RHICmdList, View.BackgroundColor);
		}

		// Depth pre-pass
		RenderMaskedPrePass(RHICmdList, View, &ParameterCollection->DepthPassInstanceCullingDrawParams);
		// Opaque and masked
		RenderMobileBasePass(RHICmdList, View, &PassParameters->InstanceCullingDrawParams, &ParameterCollection->SkyPassInstanceCullingDrawParams);

		PostRenderBasePass(RHICmdList, View);
	});

	RenderMobileDebugViewMode(GraphBuilder, View, SceneTextures, InstanceCullingManager, MakeMobileDebugViewPassInputs(PassParameters->View, PassParameters->RenderTargets));

	// resolve MSAA depth
	if (!bIsFullDepthPrepassEnabled)
	{
		AddResolveSceneDepthPass(GraphBuilder, View, SceneTextures.Depth);
	}
	if (bRequiresSceneDepthAux)
	{
		AddResolveSceneColorPass(GraphBuilder, View, SceneTextures.DepthAux);
	}
	if (FrameConfiguration->HZBDepthDecision.ShouldRenderHZB() && !bIsFullDepthPrepassEnabled)
	{
		RenderHZB(GraphBuilder, SceneTextures.Depth.Resolve);
	}

	if (ViewOcclusionQueries != nullptr)
	{
		FMobileOcclusionPassParameters* OcclusionPassParams = GraphBuilder.AllocParameters<FMobileOcclusionPassParameters>();
		OcclusionPassParams->View = PassParameters->View;
		OcclusionPassParams->OcclusionFeedback = CreateMobileOcclusionFeedbackUAV(GraphBuilder, View, ViewOcclusionQueries);
		OcclusionPassParams->RenderTargets.DepthStencil = FDepthStencilBinding(SceneTextures.Depth.Resolve, ERenderTargetLoadAction::ELoad, FExclusiveDepthStencil::DepthRead_StencilNop);
		OcclusionPassParams->RenderTargets.MultiViewCount = PassParameters->RenderTargets.MultiViewCount;
		OcclusionPassParams->RenderTargets.NumOcclusionQueries = ComputeNumOcclusionQueriesToBatch();

		GraphBuilder.AddPass(
			RDG_EVENT_NAME("RenderOcclusion"),
			OcclusionPassParams,
			ERDGPassFlags::Raster | ERDGPassFlags::NeverMerge | ERDGPassFlags::NeverCull,
			[this, OcclusionPassParams, ViewContext, ViewQueries = MoveTemp(*ViewOcclusionQueries)](FRHICommandListImmediate& RHICmdList)
			{
				FViewInfo& View = *ViewContext.ViewInfo;
				RenderOcclusion(RHICmdList, View, ViewQueries, OcclusionPassParams->OcclusionFeedback);
			});
	}

	FExclusiveDepthStencil::Type ExclusiveDepthStencil = FExclusiveDepthStencil::DepthRead_StencilRead;
	if (bModulatedShadowsInUse)
	{
		// FIXME: modulated shadows write to stencil
		ExclusiveDepthStencil = FExclusiveDepthStencil::DepthRead_StencilWrite;
	}

	ESceneTextureSetupMode SetupMode = ESceneTextureSetupMode::SceneDepth | ESceneTextureSetupMode::SceneDepthAux | ESceneTextureSetupMode::CustomDepth;

	struct FForwardSecondPassParameterCollection
	{
		FMobileRenderPassParameters PassParameters;
		FInstanceCullingDrawParams MeshDecalSceneColorInstanceCullingDrawParams;
	};
	auto SecondParameterCollection = GraphBuilder.AllocParameters<FForwardSecondPassParameterCollection>();

	auto SecondPassParameters = &SecondParameterCollection->PassParameters;
	*SecondPassParameters = *PassParameters;
	SecondPassParameters->MobileBasePass = CreateMobileBasePassUniformBuffer(GraphBuilder, View, EMobileBasePass::Translucent, SetupMode);
	SecondPassParameters->MobileFog = CreateMobileFogUniformBuffer(GraphBuilder, View, SetupMode);
	SecondPassParameters->RenderTargets[0].SetLoadAction(ERenderTargetLoadAction::ELoad);
	SecondPassParameters->RenderTargets[1] = FRenderTargetBinding();
	SecondPassParameters->RenderTargets.DepthStencil.SetResolveTexture(nullptr);
	SecondPassParameters->RenderTargets.DepthStencil.SetDepthLoadAction(ERenderTargetLoadAction::ELoad);
	SecondPassParameters->RenderTargets.DepthStencil.SetStencilLoadAction(ERenderTargetLoadAction::ELoad);
	SecondPassParameters->RenderTargets.DepthStencil.SetDepthStencilAccess(ExclusiveDepthStencil);

	BuildMeshRenderingCommands(GraphBuilder, EMeshPass::MeshDecal_SceneColor, View, Scene->GPUScene, InstanceCullingManager, SecondParameterCollection->MeshDecalSceneColorInstanceCullingDrawParams);
	BuildMeshRenderingCommands(GraphBuilder, StandardTranslucencyMeshPass, View, Scene->GPUScene, InstanceCullingManager, SecondPassParameters->InstanceCullingDrawParams);

	const bool bRenderTranslucency = ShouldRenderMobileTranslucency(View, StandardTranslucencyPass, Views);

	GraphBuilder.AddPass(
		RDG_EVENT_NAME("DecalsAndTranslucency"),
		SecondPassParameters,
		ERDGPassFlags::Raster,
		[this, SecondParameterCollection, ViewContext, bRenderTranslucency, &SceneTextures](FRHICommandList& RHICmdList)
	{
		FViewInfo& View = *ViewContext.ViewInfo;
		auto SecondPassParameters = &SecondParameterCollection->PassParameters;
			
		// scene depth is read only and can be fetched
		RenderDecals(RHICmdList, View, EDecalRenderTargetMode::SceneColor, &SecondParameterCollection->MeshDecalSceneColorInstanceCullingDrawParams);
		RenderModulatedShadowProjections(RHICmdList, ViewContext.ViewIndex, View);
		GetSceneExtensionRenderer<FHeightFogSceneRenderer>().RenderFog(RHICmdList, View, SecondPassParameters->InstanceCullingDrawParams.Scene);
		if (bRenderTranslucency)
		{
			RenderTranslucency(RHICmdList, View, StandardTranslucencyMeshPass, &SecondPassParameters->InstanceCullingDrawParams);
		}

		// Pre-tonemap before MSAA resolve (iOS only)
		PreTonemapMSAA(RHICmdList, SceneTextures);
	});

	AddResolveSceneColorPass(GraphBuilder, View, SceneTextures.Color);
}

class FMobileDeferredCopyPLSPS : public FGlobalShader
{
	DECLARE_SHADER_TYPE(FMobileDeferredCopyPLSPS, Global);

	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
	{
		FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
	}

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters)
	{
		return IsMobilePlatform(Parameters.Platform) && IsMobileDeferredShadingEnabled(Parameters.Platform);
	}

	/** Default constructor. */
	FMobileDeferredCopyPLSPS() {}

	/** Initialization constructor. */
	FMobileDeferredCopyPLSPS(const ShaderMetaType::CompiledShaderInitializerType& Initializer)
		: FGlobalShader(Initializer)
	{
	}
};

IMPLEMENT_SHADER_TYPE(, FMobileDeferredCopyPLSPS, TEXT("/Engine/Private/MobileDeferredUtils.usf"), TEXT("MobileDeferredCopyPLSPS"), SF_Pixel);

class FMobileDeferredCopyDepthPS : public FGlobalShader
{
	DECLARE_SHADER_TYPE(FMobileDeferredCopyDepthPS, Global);

	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
	{
		FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
	}

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters)
	{
		return IsMobilePlatform(Parameters.Platform) && IsMobileDeferredShadingEnabled(Parameters.Platform);
	}

	/** Default constructor. */
	FMobileDeferredCopyDepthPS() {}

	/** Initialization constructor. */
	FMobileDeferredCopyDepthPS(const ShaderMetaType::CompiledShaderInitializerType& Initializer)
		: FGlobalShader(Initializer)
	{
	}
};

IMPLEMENT_SHADER_TYPE(, FMobileDeferredCopyDepthPS, TEXT("/Engine/Private/MobileDeferredUtils.usf"), TEXT("MobileDeferredCopyDepthPS"), SF_Pixel);

template<class T>
void MobileDeferredCopyBuffer(FRHICommandList& RHICmdList, const FViewInfo& View)
{
	FGraphicsPipelineStateInitializer GraphicsPSOInit;
	RHICmdList.ApplyCachedRenderTargets(GraphicsPSOInit);
	GraphicsPSOInit.BlendState = TStaticBlendState<>::GetRHI();
	GraphicsPSOInit.RasterizerState = TStaticRasterizerState<>::GetRHI();
	GraphicsPSOInit.DepthStencilState = TStaticDepthStencilState<false, CF_Always>::GetRHI();

	TShaderMapRef<FPostProcessVS> VertexShader(View.ShaderMap);
	TShaderMapRef<T> PixelShader(View.ShaderMap);

	GraphicsPSOInit.BoundShaderState.VertexDeclarationRHI = GFilterVertexDeclaration.VertexDeclarationRHI;
	GraphicsPSOInit.BoundShaderState.VertexShaderRHI = VertexShader.GetVertexShader();
	GraphicsPSOInit.BoundShaderState.PixelShaderRHI = PixelShader.GetPixelShader();
	GraphicsPSOInit.PrimitiveType = PT_TriangleList;
	SetGraphicsPipelineState(RHICmdList, GraphicsPSOInit, 0u);

	DrawRectangle(
		RHICmdList,
		0, 0,
		View.ViewRect.Width(), View.ViewRect.Height(),
		View.ViewRect.Min.X, View.ViewRect.Min.Y,
		View.ViewRect.Width(), View.ViewRect.Height(),
		FIntPoint(View.ViewRect.Width(), View.ViewRect.Height()),
		View.GetSceneTexturesConfig().Extent,
		VertexShader);
}

bool UsingPixelLocalStorage(const FStaticShaderPlatform ShaderPlatform)
{
	return IsAndroidOpenGLESPlatform(ShaderPlatform) && GSupportsPixelLocalStorage && GSupportsShaderDepthStencilFetch;
}

FColorTargets FMobileSceneRenderer::GetColorTargets_Deferred(FSceneTextures& SceneTextures)
{
	FColorTargets ColorTargets;

	// If we are using GL and don't have FBF support, use PLS
	bool bUsingPixelLocalStorage = UsingPixelLocalStorage(ShaderPlatform);

	if (bUsingPixelLocalStorage)
	{
		ColorTargets.Add(SceneTextures.Color.Target);
	}
	else
	{
		ColorTargets.Add(SceneTextures.Color.Target);
		ColorTargets.Add(SceneTextures.GBufferA);
		ColorTargets.Add(SceneTextures.GBufferB);
		ColorTargets.Add(SceneTextures.GBufferC);
		
		if (MobileUsesExtendedGBuffer(ShaderPlatform))
		{
			ColorTargets.Add(SceneTextures.GBufferD);
		}

		if (bRequiresSceneDepthAux)
		{
			ColorTargets.Add(SceneTextures.DepthAux.Target);
		}
	}

	return ColorTargets;
}

FRenderTargetBindingSlots FMobileSceneRenderer::InitRenderTargetBindings_Deferred(FSceneTextures& SceneTextures, TArray<FRDGTextureRef, TInlineAllocator<6>>& ColorTargets)
{
	TArrayView<FRDGTextureRef> BasePassTexturesView = MakeArrayView(ColorTargets);
	FRenderTargetBindingSlots BasePassRenderTargets = GetRenderTargetBindings(ERenderTargetLoadAction::EClear, BasePassTexturesView);
	const ERenderTargetLoadAction DepthStencilLoadAction = bIsFullDepthPrepassEnabled ? ERenderTargetLoadAction::ELoad : ERenderTargetLoadAction::EClear;
	BasePassRenderTargets.DepthStencil = FDepthStencilBinding(SceneTextures.Depth.Target, DepthStencilLoadAction, DepthStencilLoadAction, Scene->GetDefaultBasePassDepthStencilAccess());
	BasePassRenderTargets.SubpassHint = ESubpassHint::None;
	BasePassRenderTargets.NumOcclusionQueries = 0u;
	BasePassRenderTargets.ShadingRateTexture = nullptr;
	
	//if the scenecolor isn't multiview but the app is, need to render as a single-view multiview due to shaders
	BasePassRenderTargets.MultiViewCount = (Views[0].bIsMobileMultiViewEnabled) ? 2 : (Views[0].Aspects.IsMobileMultiViewEnabled() ? 1 : 0);

#if WITH_EDITOR
	if (ViewFamily.EngineShowFlags.As<FPrimitiveShowFlags>().Wireframe)
	{
		BasePassRenderTargets[0].SetTexture(SceneTextures.EditorPrimitiveColor);
		BasePassRenderTargets[0].SetResolveTexture(nullptr);
		BasePassRenderTargets.DepthStencil.SetTexture(SceneTextures.EditorPrimitiveDepth);
		BasePassRenderTargets.DepthStencil.SetResolveTexture(nullptr);
	}
#endif

	return BasePassRenderTargets;
}

void FMobileSceneRenderer::RenderDeferredSinglePass(FRDGBuilder& GraphBuilder, FSceneTextures& SceneTextures, const FSortedLightSetSceneInfo& SortedLightSet, FMobileBasePassTextures& BasePassTextures, FInstanceCullingManager& InstanceCullingManager)
{
	bool bUsingPixelLocalStorage = UsingPixelLocalStorage(ShaderPlatform);
	FColorTargets ColorTargets = GetColorTargets_Deferred(SceneTextures);
	FRenderTargetBindingSlots BasePassRenderTargets = InitRenderTargetBindings_Deferred(SceneTextures, ColorTargets);
	const FRDGSystemTextures& SystemTextures = FRDGSystemTextures::Get(GraphBuilder);
	FLightFunctionAtlasSceneRenderer& LightFunctionAtlasRenderer = GetSceneExtensionRenderer<FLightFunctionAtlasSceneRenderer>();
	FHeightFogSceneRenderer& HeightFogRenderer = GetSceneExtensionRenderer<FHeightFogSceneRenderer>();
	
	FRenderViewContextArray RenderViews;
	GetRenderViews(Views, RenderViews);

	bool bDoOcclusionQueries = (!bIsFullDepthPrepassEnabled && DoOcclusionQueries(ViewFamily));
	FViewOcclusionQueriesPerView QueriesPerView;
	if (bDoOcclusionQueries)
	{
		AllocateOcclusionTests(Scene, QueriesPerView, Views, VisibleLightInfos);
		bDoOcclusionQueries = QueriesPerView.Num() > 0;
	}

	bool bRenderDeferredLighting = ViewFamily.EngineShowFlags.As<FLightingShowFlags>().Lighting && ViewFamily.EngineShowFlags.As<FLightingShowFlags>().DeferredLighting;

	for (FRenderViewContext& ViewContext : RenderViews)
	{
		FViewInfo& View = *ViewContext.ViewInfo;

		SCOPED_GPU_MASK(GraphBuilder.RHICmdList, !View.IsInstancedStereo() ? View.GPUMask : (View.GPUMask | View.GetInstancedView()->GPUMask));
		SCOPED_CONDITIONAL_DRAW_EVENTF(GraphBuilder.RHICmdList, EventView, RenderViews.Num() > 1, TEXT("View%d"), ViewContext.ViewIndex);

		if (!ViewContext.bIsFirstView)
		{
			// Load targets for a non-first view 
			for (int32 i = 0; i < ColorTargets.Num(); ++i)
			{
				BasePassRenderTargets[i].SetLoadAction(ERenderTargetLoadAction::ELoad);
			}
			BasePassRenderTargets.DepthStencil.SetDepthLoadAction(ERenderTargetLoadAction::ELoad);
			BasePassRenderTargets.DepthStencil.SetStencilLoadAction(ERenderTargetLoadAction::ELoad);
			BasePassRenderTargets.DepthStencil.SetDepthStencilAccess(Scene->GetDefaultBasePassDepthStencilAccess());
		}

		View.BeginRenderView();

		UpdateDirectionalLightUniformBuffers(GraphBuilder, View);

		ESceneTextureSetupMode SetupMode = (bIsFullDepthPrepassEnabled ?
			(ESceneTextureSetupMode::SceneDepth | ESceneTextureSetupMode::SceneVelocity) : ESceneTextureSetupMode::None) | ESceneTextureSetupMode::CustomDepth;

		struct FDeferredSinglePassParameterCollection
		{
			FMobileRenderPassParameters PassParameters;
			FInstanceCullingDrawParams DepthPassInstanceCullingDrawParams;
			FInstanceCullingDrawParams SkyPassInstanceCullingDrawParams;
			FInstanceCullingDrawParams MeshDecalSceneColorAndGBufferInstanceCullingDrawParams;
			FInstanceCullingDrawParams TranslucencyInstanceCullingDrawParams;
		};
		auto ParameterCollection = GraphBuilder.AllocParameters<FDeferredSinglePassParameterCollection>();

		auto PassParameters = &ParameterCollection->PassParameters;
		PassParameters->View = View.GetShaderParameters();
		PassParameters->MobileBasePass = CreateMobileBasePassUniformBuffer(GraphBuilder, View, EMobileBasePass::Opaque, SetupMode, BasePassTextures);
		PassParameters->MobileFog = CreateMobileFogUniformBuffer(GraphBuilder, View, SetupMode);
		PassParameters->LocalFogVolume = View.LocalFogVolumeViewData.UniformBuffer;
		PassParameters->LocalFogVolumeTileDrawIndirectBuffer = View.LocalFogVolumeViewData.GPUTileDrawIndirectBuffer;
		PassParameters->LocalFogVolumeTileDataTexture = View.LocalFogVolumeViewData.TileDataTextureArraySRV;
		PassParameters->LocalFogVolumeTileDataBuffer = View.LocalFogVolumeViewData.GPUTileDataBufferSRV;
		PassParameters->HalfResLocalFogVolumeViewSRV = View.LocalFogVolumeViewData.HalfResLocalFogVolumeViewSRV;
		PassParameters->HalfResLocalFogVolumeDepthSRV = View.LocalFogVolumeViewData.HalfResLocalFogVolumeDepthSRV;
		PassParameters->LightFunctionAtlas = LightFunctionAtlasRenderer.GetLightFunctionAtlas().GetLightFunctionAtlasGlobalParameters(GraphBuilder, View.LightFunctionAtlasViewData.GetViewIndex());
		PassParameters->RenderTargets = BasePassRenderTargets;
		PassParameters->RenderTargets.SubpassHint = ESubpassHint::DeferredShadingSubpass;
		const EMobileSSRQuality MobileSSRQuality = ActiveMobileSSRQuality(View, bShouldRenderVelocities);
		PassParameters->RenderTargets.NumOcclusionQueries = bDoOcclusionQueries ? ComputeNumOcclusionQueriesToBatch() : 0u;
		PassParameters->OcclusionFeedback = CreateMobileOcclusionFeedbackUAV(GraphBuilder, View, bDoOcclusionQueries ? &QueriesPerView[ViewContext.ViewIndex] : nullptr);

		if (!bIsFullDepthPrepassEnabled)
		{
			BuildMeshRenderingCommands(GraphBuilder, EMeshPass::DepthPass, View, Scene->GPUScene, InstanceCullingManager, ParameterCollection->DepthPassInstanceCullingDrawParams);
		}
		BuildMeshRenderingCommands(GraphBuilder, EMeshPass::BasePass, View, Scene->GPUScene, InstanceCullingManager, PassParameters->InstanceCullingDrawParams);
		BuildMeshRenderingCommands(GraphBuilder, EMeshPass::SkyPass, View, Scene->GPUScene, InstanceCullingManager, ParameterCollection->SkyPassInstanceCullingDrawParams);
		BuildMeshRenderingCommands(GraphBuilder, EMeshPass::MeshDecal_SceneColorAndGBuffer, View, Scene->GPUScene, InstanceCullingManager, ParameterCollection->MeshDecalSceneColorAndGBufferInstanceCullingDrawParams);
		BuildMeshRenderingCommands(GraphBuilder, StandardTranslucencyMeshPass, View, Scene->GPUScene, InstanceCullingManager, ParameterCollection->TranslucencyInstanceCullingDrawParams);
		const bool bRenderTranslucency = ShouldRenderMobileTranslucency(View, StandardTranslucencyPass, Views);

		GraphBuilder.AddPass(
			RDG_EVENT_NAME("SceneColorRendering"),
			PassParameters,
			// the second view pass should not be merged with the first view pass on mobile since the subpass would not work properly.
			ERDGPassFlags::Raster | ERDGPassFlags::NeverMerge,
			[this, 
			&HeightFogRenderer, 
			ParameterCollection, 
			ViewContext, 
			MobileSSRQuality, 
			&SortedLightSet, 
			bUsingPixelLocalStorage,
			bDoOcclusionQueries, 
			bRenderDeferredLighting,
			bRenderTranslucency,
			ViewQueries = (bDoOcclusionQueries) ? MoveTemp(QueriesPerView[ViewContext.ViewIndex]) : FViewOcclusionQueries()](FRHICommandList& RHICmdList)
			{
				FViewInfo& View = *ViewContext.ViewInfo;
				auto PassParameters = &ParameterCollection->PassParameters;

				// Depth pre-pass
				RenderMaskedPrePass(RHICmdList, View, &ParameterCollection->DepthPassInstanceCullingDrawParams);
				// Opaque and masked
				RenderMobileBasePass(RHICmdList, View, &PassParameters->InstanceCullingDrawParams, &ParameterCollection->SkyPassInstanceCullingDrawParams);

				PostRenderBasePass(RHICmdList, View);
				// SceneColor + GBuffer write, SceneDepth is read only
				RHICmdList.NextSubpass();
				RenderDecals(RHICmdList, View, EDecalRenderTargetMode::SceneColorAndGBuffer, &ParameterCollection->MeshDecalSceneColorAndGBufferInstanceCullingDrawParams);
				// SceneColor write, SceneDepth is read only
				RHICmdList.NextSubpass();
				if (bRenderDeferredLighting)
				{
					MobileDeferredShadingPass(RHICmdList, ViewContext.ViewIndex, Views.Num(), View, *Scene, SortedLightSet, VisibleLightInfos, MobileSSRQuality, FrameConfiguration->bUsesShadowMask, PassParameters->LightFunctionAtlas.GetUniformBuffer());
				}

				if (bUsingPixelLocalStorage)
				{
					MobileDeferredCopyBuffer<FMobileDeferredCopyPLSPS>(RHICmdList, View);
				}

				HeightFogRenderer.RenderFog(RHICmdList, View, PassParameters->InstanceCullingDrawParams.Scene);
				if (bRenderTranslucency)
				{
					RenderTranslucency(RHICmdList, View, StandardTranslucencyMeshPass, &ParameterCollection->TranslucencyInstanceCullingDrawParams);
				}

				if (bDoOcclusionQueries)
				{
					// Issue occlusion queries
					RenderOcclusion(RHICmdList, View, ViewQueries, PassParameters->OcclusionFeedback);
				}
			});

		RenderMobileDebugViewMode(GraphBuilder, View, SceneTextures, InstanceCullingManager, MakeMobileDebugViewPassInputs(PassParameters->View, PassParameters->RenderTargets));
	}
}

void FMobileSceneRenderer::RenderDeferredMultiPassDecals(FRDGBuilder& GraphBuilder, FViewInfo& View, FSceneTextures& SceneTextures, FInstanceCullingManager& InstanceCullingManager)
{
	// Mesh and projected decals draw in the mesh decal passes.
	if (!AreDecalsEnabled(View) ||
		(!HasAnyDraw(View.ParallelMeshDrawCommandPasses[EMeshPass::MeshDecal_SceneColorAndGBuffer])
			&& !HasAnyDraw(View.ParallelMeshDrawCommandPasses[EMeshPass::MeshDecal_SceneColorAndGBufferNoNormal])))
	{
		// Skip decal render-pass if there is nothing to draw
		return;
	}

	View.BeginRenderView();

	const EDecalRenderTargetMode DecalRenderTargetModes[] = { EDecalRenderTargetMode::SceneColorAndGBuffer, EDecalRenderTargetMode::SceneColorAndGBufferNoNormal };
	constexpr const TCHAR* PassNames[2] = { TEXT("SceneColorAndGBuffer"), TEXT("SceneColorAndGBufferNoNormal")};

	for (const EDecalRenderTargetMode DecalRenderTargetMode : DecalRenderTargetModes)
	{
		EMeshPass::Type MeshDecalsPass = DecalRendering::GetMeshPassType(DecalRenderTargetMode);

		if (!HasAnyDraw(View.ParallelMeshDrawCommandPasses[MeshDecalsPass]))
		{
			continue;
		}

		auto PassParameters = GraphBuilder.AllocParameters<FMobileRenderPassParameters>();
		PassParameters->View = View.GetShaderParameters();
		
		uint32 ColorTargetIndex = 0;
		FRenderTargetBindingSlots& RenderTargets = PassParameters->RenderTargets;
		RenderTargets[ColorTargetIndex++] = FRenderTargetBinding(SceneTextures.Color.Target, ERenderTargetLoadAction::ELoad);
		if (DecalRenderTargetMode != EDecalRenderTargetMode::SceneColorAndGBufferNoNormal)
		{
			RenderTargets[ColorTargetIndex++] = FRenderTargetBinding(SceneTextures.GBufferA, ERenderTargetLoadAction::ELoad);
		}
		RenderTargets[ColorTargetIndex++] = FRenderTargetBinding(SceneTextures.GBufferB, ERenderTargetLoadAction::ELoad);
		RenderTargets[ColorTargetIndex++] = FRenderTargetBinding(SceneTextures.GBufferC, ERenderTargetLoadAction::ELoad);
		RenderTargets.DepthStencil = FDepthStencilBinding(
			SceneTextures.Depth.Target,
			ERenderTargetLoadAction::ELoad,
			ERenderTargetLoadAction::ELoad,
			FExclusiveDepthStencil::DepthRead_StencilWrite);

		ESceneTextureSetupMode TextureReadAccess = ESceneTextureSetupMode::SceneDepth | ESceneTextureSetupMode::CustomDepth;
		if (DecalRenderTargetMode == EDecalRenderTargetMode::SceneColorAndGBufferNoNormal)
		{
			TextureReadAccess |= ESceneTextureSetupMode::GBufferA;
		}
		PassParameters->MobileBasePass = CreateMobileBasePassUniformBuffer(GraphBuilder, View, EMobileBasePass::Opaque, TextureReadAccess);
		PassParameters->RenderTargets = RenderTargets;

		BuildMeshRenderingCommands(GraphBuilder, MeshDecalsPass, View, Scene->GPUScene, InstanceCullingManager, PassParameters->InstanceCullingDrawParams);

		GraphBuilder.AddPass(
			RDG_EVENT_NAME("Decals_%s", DecalRendering::GetRenderTargetModeName(DecalRenderTargetMode)),
			PassParameters,
			ERDGPassFlags::Raster,
			[this, DecalRenderTargetMode, PassParameters, &View](FRDGAsyncTask, FRHICommandList& RHICmdList)
			{
				RenderDecals(RHICmdList, View, DecalRenderTargetMode, &PassParameters->InstanceCullingDrawParams);
			});
	}
}

void FMobileSceneRenderer::RenderDeferredMultiPassTranslucency(
	FRDGBuilder& GraphBuilder,
	FViewInfo& View,
	FSceneTextures& SceneTextures,
	const FMobileDeferredPassSetup& PassSetup,
	FRDGTextureRef SceneDepthCopyTexture,
	bool bRenderSingleLayerWater,
	bool bIsCameraUnderWater)
{
	FMobileDeferredTranslucentPassParameters* PassParameters = GraphBuilder.AllocParameters<FMobileDeferredTranslucentPassParameters>();
	PassParameters->View = PassSetup.View;
	PassParameters->InstanceCullingDrawParams = PassSetup.TranslucencyInstanceCullingDrawParams;
	PassParameters->MobileBasePass = PassSetup.MobileBasePass;
	PassParameters->RenderTargets = PassSetup.RenderTargets;

	// No need to copy SceneColor before translucencies when underwater
	if (View.TranslucentPrimCount.UseSceneColorCopy(StandardTranslucencyPass) && (!bRenderSingleLayerWater || !bIsCameraUnderWater))
	{
		FRDGTextureRef SceneColorCopyTexture = AddCopySceneColorPass(GraphBuilder, Views, SceneTextures.Color, false, false, true);
		FMobileBasePassUniformParameters* TranslucencyUniformParameters = GraphBuilder.AllocParameters(PassSetup.BasePassUniformParameters);
		if (SceneColorCopyTexture != nullptr)
		{
			TranslucencyUniformParameters->SceneColorCopyTexture = SceneColorCopyTexture;
		}
		if (SceneDepthCopyTexture != nullptr)
		{
			TranslucencyUniformParameters->SceneDepthCopyTexture = SceneDepthCopyTexture;
		}

		PassParameters->MobileBasePass = GraphBuilder.CreateUniformBuffer(TranslucencyUniformParameters);
	}

	// Deferred culling finalizes draw offsets in this original allocation.
	const FInstanceCullingDrawParams* TranslucencyDrawParams = &PassSetup.TranslucencyInstanceCullingDrawParams;
	GraphBuilder.AddPass(
		RDG_EVENT_NAME("Translucency"),
		PassParameters,
		ERDGPassFlags::Raster,
		[this, &View, TranslucencyDrawParams](FRDGAsyncTask, FRHICommandList& RHICmdList)
		{
			RenderTranslucency(RHICmdList, View, StandardTranslucencyMeshPass, TranslucencyDrawParams);
		});
}

void FMobileSceneRenderer::RenderDeferredMultiPassSingleLayerWater(
	FRDGBuilder& GraphBuilder,
	FViewInfo& View,
	FSceneTextures& SceneTextures,
	FMobileBasePassTextures& BasePassTextures,
	FInstanceCullingManager& InstanceCullingManager,
	const FMobileDeferredPassSetup& PassSetup,
	FRDGTextureRef SceneDepthCopyTexture)
{
	RDG_EVENT_SCOPE_STAT(GraphBuilder, SingleLayerWater, "SingleLayerWater");

	FMobileDeferredTranslucentPassParameters* SLWPassParameters = GraphBuilder.AllocParameters<FMobileDeferredTranslucentPassParameters>();
	SLWPassParameters->View = PassSetup.View;
	SLWPassParameters->RenderTargets = PassSetup.RenderTargets;
	SLWPassParameters->RenderTargets.DepthStencil = FDepthStencilBinding(PassSetup.RenderTargets.DepthStencil.GetTexture(), ERenderTargetLoadAction::ELoad, FExclusiveDepthStencil::DepthWrite_StencilWrite);

	// Water samples SceneDepthCopyTexture while writing scene depth.
	ESceneTextureSetupMode SetupMode =
		ESceneTextureSetupMode::CustomDepth |
		ESceneTextureSetupMode::SceneVelocity |
		ESceneTextureSetupMode::GBuffers |
		ESceneTextureSetupMode::SceneDepthAux;

	FMobileBasePassUniformParameters* SLWBasePassParameters = GraphBuilder.AllocParameters<FMobileBasePassUniformParameters>();
	SetupMobileBasePassUniformParameters(GraphBuilder, View, EMobileBasePass::Translucent, SetupMode, *SLWBasePassParameters, BasePassTextures);
	
	FRDGTextureRef SceneColorCopyTexture = AddCopySceneColorPass(GraphBuilder, Views, SceneTextures.Color, false, false, false);
	if (SceneColorCopyTexture != nullptr)
	{
		SLWBasePassParameters->SceneColorCopyTexture = SceneColorCopyTexture;
	}
	if (SceneDepthCopyTexture != nullptr)
	{
		SLWBasePassParameters->SceneDepthCopyTexture = SceneDepthCopyTexture;
	}
	SLWPassParameters->MobileBasePass = GraphBuilder.CreateUniformBuffer(SLWBasePassParameters);
	
	BuildMeshRenderingCommands(GraphBuilder, EMeshPass::SingleLayerWaterPass, View, Scene->GPUScene, InstanceCullingManager, SLWPassParameters->InstanceCullingDrawParams);

	GraphBuilder.AddPass(
		RDG_EVENT_NAME("SingleLayerWater"),
		SLWPassParameters,
		ERDGPassFlags::Raster,
		[this, &View, SLWPassParameters](FRDGAsyncTask, FRHICommandList& RHICmdList)
		{
			RHICmdList.SetViewport(View.ViewRect.Min.X, View.ViewRect.Min.Y, 0.0f, View.ViewRect.Max.X, View.ViewRect.Max.Y, 1.0f);

			if (auto* Pass = View.ParallelMeshDrawCommandPasses[EMeshPass::SingleLayerWaterPass])
			{
				Pass->Draw(RHICmdList, &SLWPassParameters->InstanceCullingDrawParams);
			}
		});
}

void FMobileSceneRenderer::RenderDeferredMultiPassBasePass(
	FRDGBuilder& GraphBuilder,
	FSceneTextures& SceneTextures,
	FInstanceCullingManager& InstanceCullingManager,
	const FMobileDeferredBasePassInputs& Inputs)
{
	const FRenderViewContext ViewContext = Inputs.ViewContext;
	FViewInfo& View = *ViewContext.ViewInfo;
	const bool bDoOcclusionQueries = Inputs.ViewOcclusionQueries != nullptr;

	struct FDeferredMultiPassParameterCollection
	{
		FMobileDeferredBasePassParameters PassParameters;
		FInstanceCullingDrawParams DepthPassInstanceCullingDrawParams;
		FInstanceCullingDrawParams SkyPassInstanceCullingDrawParams;
	};
	FDeferredMultiPassParameterCollection* ParameterCollection = GraphBuilder.AllocParameters<FDeferredMultiPassParameterCollection>();

	FMobileDeferredBasePassParameters* PassParameters = &ParameterCollection->PassParameters;
	PassParameters->View = View.GetShaderParameters();
	ESceneTextureSetupMode SetupMode = bIsFullDepthPrepassEnabled ? ESceneTextureSetupMode::SceneDepth : ESceneTextureSetupMode::None;
	PassParameters->MobileBasePass = CreateMobileBasePassUniformBuffer(GraphBuilder, View, EMobileBasePass::Opaque, SetupMode, Inputs.BasePassTextures, false, true);
	PassParameters->RenderTargets = Inputs.RenderTargets;
	if (!ViewContext.bIsFirstView)
	{
		for (int32 ColorTargetIndex = 0; ColorTargetIndex < Inputs.NumColorTargets; ++ColorTargetIndex)
		{
			PassParameters->RenderTargets[ColorTargetIndex].SetLoadAction(ERenderTargetLoadAction::ELoad);
		}
		PassParameters->RenderTargets.DepthStencil.SetDepthLoadAction(ERenderTargetLoadAction::ELoad);
		PassParameters->RenderTargets.DepthStencil.SetStencilLoadAction(ERenderTargetLoadAction::ELoad);
		PassParameters->RenderTargets.DepthStencil.SetDepthStencilAccess(Scene->GetDefaultBasePassDepthStencilAccess());
	}

	PassParameters->RenderTargets.NumOcclusionQueries = bDoOcclusionQueries ? ComputeNumOcclusionQueriesToBatch() : 0u;
	PassParameters->OcclusionFeedback = CreateMobileOcclusionFeedbackUAV(GraphBuilder, View, Inputs.ViewOcclusionQueries);

	if (!bIsFullDepthPrepassEnabled)
	{
		BuildMeshRenderingCommands(GraphBuilder, EMeshPass::DepthPass, View, Scene->GPUScene, InstanceCullingManager, ParameterCollection->DepthPassInstanceCullingDrawParams);
	}
	BuildMeshRenderingCommands(GraphBuilder, EMeshPass::BasePass, View, Scene->GPUScene, InstanceCullingManager, PassParameters->InstanceCullingDrawParams);
	BuildMeshRenderingCommands(GraphBuilder, EMeshPass::SkyPass, View, Scene->GPUScene, InstanceCullingManager, ParameterCollection->SkyPassInstanceCullingDrawParams);

	GraphBuilder.AddPass(
		RDG_EVENT_NAME("BasePass"),
		PassParameters,
		ERDGPassFlags::Raster,
		[this,
		ParameterCollection,
		ViewContext,
		bDoOcclusionQueries,
		ViewQueries = Inputs.ViewOcclusionQueries ? MoveTemp(*Inputs.ViewOcclusionQueries) : FViewOcclusionQueries()]
		(FRHICommandList& RHICmdList)
		{
			FMobileDeferredBasePassParameters* PassParameters = &ParameterCollection->PassParameters;
			FViewInfo& View = *ViewContext.ViewInfo;

			RenderMaskedPrePass(RHICmdList, View, &ParameterCollection->DepthPassInstanceCullingDrawParams);
			RenderMobileBasePass(RHICmdList, View, &PassParameters->InstanceCullingDrawParams, &ParameterCollection->SkyPassInstanceCullingDrawParams);

			PostRenderBasePass(RHICmdList, View);

			if (bDoOcclusionQueries)
			{
				RenderOcclusion(RHICmdList, View, ViewQueries, PassParameters->OcclusionFeedback);
			}
		});

	RenderMobileDebugViewMode(GraphBuilder, View, SceneTextures, InstanceCullingManager, MakeMobileDebugViewPassInputs(PassParameters->View, PassParameters->RenderTargets));
}

void FMobileSceneRenderer::RenderDeferredMultiPass(FRDGBuilder& GraphBuilder, FSceneTextures& SceneTextures, const FSortedLightSetSceneInfo& SortedLightSet, FMobileBasePassTextures& BasePassTextures, FInstanceCullingManager& InstanceCullingManager, FLumenSceneFrameTemporaries* LumenFrameTemporaries)
{
	FColorTargets ColorTargets = GetColorTargets_Deferred(SceneTextures);
	FRenderTargetBindingSlots BasePassRenderTargets = InitRenderTargetBindings_Deferred(SceneTextures, ColorTargets);
	const FRDGSystemTextures& SystemTextures = FRDGSystemTextures::Get(GraphBuilder);
	FLightFunctionAtlasSceneRenderer& LightFunctionAtlasRenderer = GetSceneExtensionRenderer<FLightFunctionAtlasSceneRenderer>();
	FDistanceFieldSceneRenderer& DistanceFieldRenderer = GetSceneExtensionRenderer<FDistanceFieldSceneRenderer>();
	FHeightFogSceneRenderer& HeightFogRenderer = GetSceneExtensionRenderer<FHeightFogSceneRenderer>();

	FRenderViewContextArray RenderViews;
	GetRenderViews(Views, RenderViews);

	bool bDoOcclusionQueries = (!bIsFullDepthPrepassEnabled && DoOcclusionQueries(ViewFamily));
	FViewOcclusionQueriesPerView QueriesPerView;
	if (bDoOcclusionQueries)
	{
		AllocateOcclusionTests(Scene, QueriesPerView, Views, VisibleLightInfos);
		bDoOcclusionQueries = QueriesPerView.Num() > 0;
	}

	for (FRenderViewContext& ViewContext : RenderViews)
	{
		FViewInfo& View = *ViewContext.ViewInfo;

		SCOPED_GPU_MASK(GraphBuilder.RHICmdList, !View.IsInstancedStereo() ? View.GPUMask : (View.GPUMask | View.GetInstancedView()->GPUMask));
		SCOPED_CONDITIONAL_DRAW_EVENTF(GraphBuilder.RHICmdList, EventView, RenderViews.Num() > 1, TEXT("View%d"), ViewContext.ViewIndex);
		
		View.BeginRenderView();

		FMobileDeferredBasePassInputs Inputs;
		Inputs.ViewContext = ViewContext;
		Inputs.RenderTargets = BasePassRenderTargets;
		Inputs.BasePassTextures = BasePassTextures;
		Inputs.NumColorTargets = ColorTargets.Num();
		Inputs.ViewOcclusionQueries = bDoOcclusionQueries ? &QueriesPerView[ViewContext.ViewIndex] : nullptr;
		RenderDeferredMultiPassBasePass(GraphBuilder, SceneTextures, InstanceCullingManager, Inputs);
	}

	SceneTextures.SetupMode = ESceneTextureSetupMode::SceneDepth | ESceneTextureSetupMode::GBuffers | ESceneTextureSetupMode::SceneDepthAux | ESceneTextureSetupMode::SceneVelocity;
	SceneTextures.UniformBuffer = CreateSceneTextureUniformBuffer(GraphBuilder, &SceneTextures, SceneTextures.SetupMode);

	if (FrameConfiguration->HZBDepthDecision.ShouldRenderHZB() && !bIsFullDepthPrepassEnabled)
	{
		RenderHZB(GraphBuilder, SceneTextures.Depth.Target);
	}

	FRendererModule& RendererModule = static_cast<FRendererModule&>(GetRendererModule());
	RendererModule.RenderPostOpaqueExtensions(GraphBuilder, Views, SceneTextures);

	RenderOpaqueFX(GraphBuilder, *this, GetSceneViews(), GetSceneUniforms(), FXSystem, SceneTextures.UniformBuffer);

	if (HeightFogRenderer.ShouldRenderMobileVolumetricFog() && !bIsFullDepthPrepassEnabled)
	{
		HeightFogRenderer.ComputeVolumetricFog(GraphBuilder, SceneTextures, VisibleLightInfos, VirtualShadowMapArray, /*bAnyViewHasGIMethodSupportingDFAO*/ true);
	}

	BasePassRenderTargets.Enumerate([](FRenderTargetBinding& RenderTarget) {
		RenderTarget.SetLoadAction(ERenderTargetLoadAction::ELoad);
		});
	BasePassRenderTargets.DepthStencil.SetDepthLoadAction(ERenderTargetLoadAction::ELoad);
	BasePassRenderTargets.DepthStencil.SetStencilLoadAction(ERenderTargetLoadAction::ELoad);
	BasePassRenderTargets.DepthStencil.SetDepthStencilAccess(FExclusiveDepthStencil::DepthRead_StencilWrite);

	// Decals
	for (FRenderViewContext& ViewContext : RenderViews)
	{
		FViewInfo& View = *ViewContext.ViewInfo;
	
		
		SCOPED_GPU_MASK(GraphBuilder.RHICmdList, !View.IsInstancedStereo() ? View.GPUMask : (View.GPUMask | View.GetInstancedView()->GPUMask));
		SCOPED_CONDITIONAL_DRAW_EVENTF(GraphBuilder.RHICmdList, EventView, RenderViews.Num() > 1, TEXT("View%d"), ViewContext.ViewIndex);

		RenderDeferredMultiPassDecals(GraphBuilder, View, SceneTextures, InstanceCullingManager);
	}

	if (!HasBeenProduced(BasePassTextures.AmbientOcclusionTexture))
	{
		// After the multipass GBuffer decals.
		BasePassTextures.AmbientOcclusionTexture = RenderAmbientOcclusion(GraphBuilder, SceneTextures, GetMobileGBufferAccess(FrameConfiguration->GBufferStorage, /* bAfterBasePass */ true));
	}

	TArray<FRDGTextureRef> DynamicBentNormalAOTextures;
	if (FrameConfiguration->bEnableDistanceFieldAO)
	{
		const FSkyLightSceneProxy* SkyLight = Scene->GetExtension<FReflectionEnvironmentSceneExtension>().GetSkyLight();
		FDistanceFieldAOParameters Parameters(SkyLight->OcclusionMaxDistance, SkyLight->Contrast);
		DistanceFieldRenderer.RenderDistanceFieldLighting(GraphBuilder, SceneTextures, Parameters, DynamicBentNormalAOTextures, false);
	}

	TArray<FMobileLumenGI, TInlineAllocator<1>> LumenGIPerView;
	LumenGIPerView.SetNum(Views.Num());
	if (LumenFrameTemporaries)
	{
		LLM_SCOPE_BYTAG(Lumen);
		FLumenSceneRenderer& LumenRenderer = GetSceneExtensionRenderer<FLumenSceneRenderer>();
		for (int32 LumenViewIndex = 0; LumenViewIndex < Views.Num(); ++LumenViewIndex)
		{
			FViewInfo& View = Views[LumenViewIndex];
			if (!IsLumenGIEnabled(View))
			{
				continue;
			}
			RDG_GPU_MASK_SCOPE(GraphBuilder, View.GPUMask);

			FLumenMeshSDFGridParameters MeshSDFGridParameters;
			LumenRadianceCache::FRadianceCacheInterpolationParameters RadianceCacheParameters;
			FLumenScreenSpaceBentNormalParameters ScreenBentNormalParameters;
			FLumenUpsampleParameters UpsampleParameters;
			const FSSDSignalTextures Signals = LumenRenderer.RenderFinalGather(GraphBuilder, SceneTextures, *LumenFrameTemporaries, /*LightingChannelsTexture*/ nullptr,
				View, LumenViewIndex, &View.PrevViewInfo, MeshSDFGridParameters, RadianceCacheParameters, ScreenBentNormalParameters, UpsampleParameters, ERDGPassFlags::Compute);
			// The irradiance field gather outputs diffuse in Textures[0] and rough specular in Textures[2].
			LumenGIPerView[LumenViewIndex] = { Signals.Textures[0], Signals.Textures[2] };
		}
	}

	if (FrameConfiguration->bRequiresShadowProjections)
	{
		if (!bIsFullDepthPrepassEnabled)
		{
			FViewInfo* MainView = Views.Num() > 0 ? &Views[0] : nullptr;
			const bool bIsMobileMultiView = SceneTextures.Config.bRequireMultiView || (MainView && MainView->Aspects.IsMobileMultiViewEnabled());

			RDG_CSV_STAT_EXCLUSIVE_SCOPE(GraphBuilder, RenderMobileShadowProjections);
			RDG_EVENT_SCOPE_STAT(GraphBuilder, ShadowProjection, "ShadowProjection");

			BasePassTextures.ScreenSpaceShadowMaskTexture = RenderMobileShadowProjections(GraphBuilder, SceneTextures.Config.Extent, bIsMobileMultiView);
		}
		RenderMobileScreenSpaceShadows(GraphBuilder, SceneTextures.Config.Extent, BasePassTextures.ScreenSpaceShadowMaskTexture);
	}

	const bool bShouldRenderSingleLayerWater = ShouldRenderSingleLayerWater(Views);
	const bool bNeedsDepthCopy = bShouldRenderSingleLayerWater;
	FRDGTextureRef SceneDepthCopyTexture = nullptr;
	if (bNeedsDepthCopy)
	{
		AddResolveSceneDepthPass(GraphBuilder, Views, SceneTextures.Depth);

		SceneDepthCopyTexture = GraphBuilder.CreateTexture(FRDGTextureDesc::Create2D(SceneTextures.Config.Extent, PF_DepthStencil, FClearValueBinding::DepthFar, TexCreate_DepthStencilTargetable | TexCreate_ShaderResource), TEXT("SceneDepthCopy"));

		for (FRenderViewContext& ViewContext : RenderViews)
		{
			FViewInfo& View = *ViewContext.ViewInfo;
			DepthCopy::AddViewDepthCopyPSPass(GraphBuilder, View, SceneTextures.Depth.Resolve, SceneDepthCopyTexture);
		}
	}

	const bool bRenderDeferredLighting = ViewFamily.EngineShowFlags.As<FLightingShowFlags>().Lighting && ViewFamily.EngineShowFlags.As<FLightingShowFlags>().DeferredLighting;

	// Lighting and translucency
	uint32 ViewIndex = 0;
	for (FRenderViewContext& ViewContext : RenderViews)
	{
		FViewInfo& View = *ViewContext.ViewInfo;
		const uint32 CurrentViewIndex = ViewIndex++;
		SCOPED_GPU_MASK(GraphBuilder.RHICmdList, !View.IsInstancedStereo() ? View.GPUMask : (View.GPUMask | View.GetInstancedView()->GPUMask));
		SCOPED_CONDITIONAL_DRAW_EVENTF(GraphBuilder.RHICmdList, EventView, RenderViews.Num() > 1, TEXT("View%d"), ViewContext.ViewIndex);

		View.BeginRenderView();
		UpdateDirectionalLightUniformBuffers(GraphBuilder, View);

		FRDGTextureRef DynamicBentNormalAOTexture = DynamicBentNormalAOTextures.IsEmpty() ? nullptr : DynamicBentNormalAOTextures[CurrentViewIndex];;
		FMobileDeferredPassSetup* MutablePassSetup = GraphBuilder.AllocParameters<FMobileDeferredPassSetup>();
		MutablePassSetup->View = View.GetShaderParameters();

		ESceneTextureSetupMode SetupMode =
			ESceneTextureSetupMode::SceneDepth |
			ESceneTextureSetupMode::CustomDepth |
			ESceneTextureSetupMode::SceneVelocity |
			ESceneTextureSetupMode::GBuffers |
			ESceneTextureSetupMode::SceneDepthAux;

		FMobileBasePassUniformParameters* BasePassParameters = GraphBuilder.AllocParameters<FMobileBasePassUniformParameters>();
		SetupMobileBasePassUniformParameters(GraphBuilder, View, EMobileBasePass::Translucent, SetupMode, *BasePassParameters, BasePassTextures);
		MutablePassSetup->BasePassUniformParameters = BasePassParameters;
		MutablePassSetup->MobileBasePass = GraphBuilder.CreateUniformBuffer(BasePassParameters);

		MutablePassSetup->LightFunctionAtlas = LightFunctionAtlasRenderer.GetLightFunctionAtlas().GetLightFunctionAtlasGlobalParameters(GraphBuilder, View.LightFunctionAtlasViewData.GetViewIndex());
		MutablePassSetup->BentNormalAOTexture = DynamicBentNormalAOTexture;
		MutablePassSetup->LumenGI = LumenGIPerView[ViewContext.ViewIndex];
		MutablePassSetup->RenderTargets = MakeMobileDeferredShadingRenderTargets(BasePassRenderTargets);

		BuildMeshRenderingCommands(GraphBuilder, StandardTranslucencyMeshPass, View, Scene->GPUScene, InstanceCullingManager, MutablePassSetup->TranslucencyInstanceCullingDrawParams);
		MutablePassSetup->Scene = GetSceneUniforms().GetBuffer(GraphBuilder);

		MutablePassSetup->MobileSSRQuality = ActiveMobileSSRQuality(View, bShouldRenderVelocities);
		const FMobileDeferredPassSetup& PassSetup = *MutablePassSetup;

		{
			RDG_EVENT_SCOPE(GraphBuilder, "LightingAndFog", ViewIndex);

			if (bRenderDeferredLighting)
			{
				{
					FMobileDeferredLightingPassParameters* PassParameters = GraphBuilder.AllocParameters<FMobileDeferredLightingPassParameters>();
					PassParameters->View = PassSetup.View;
					PassParameters->Scene = PassSetup.Scene;
					PassParameters->MobileBasePass = PassSetup.MobileBasePass;
					PassParameters->BentNormalAOTexture = PassSetup.BentNormalAOTexture;
					PassParameters->LightFunctionAtlas = PassSetup.LightFunctionAtlas;
					PassParameters->LumenDiffuseIndirect = PassSetup.LumenGI.DiffuseIndirect;
					PassParameters->LumenRoughSpecularIndirect = PassSetup.LumenGI.RoughSpecularIndirect;
					PassParameters->RenderTargets = PassSetup.RenderTargets;
					const EMobileSSRQuality MobileSSRQuality = PassSetup.MobileSSRQuality;
					const FMobileLumenGI LumenGI = PassSetup.LumenGI;
					GraphBuilder.AddPass(
						RDG_EVENT_NAME("Lighting"),
						PassParameters,
						ERDGPassFlags::Raster,
						[this, PassParameters, ViewContext, MobileSSRQuality, LumenGI, &SortedLightSet](FRHICommandList& RHICmdList)
						{
							FViewInfo& View = *ViewContext.ViewInfo;
							MobileDeferredShadingPass(RHICmdList, ViewContext.ViewIndex, Views.Num(), View, *Scene, SortedLightSet, VisibleLightInfos, MobileSSRQuality, FrameConfiguration->bUsesShadowMask, PassParameters->LightFunctionAtlas.GetUniformBuffer(), PassParameters->BentNormalAOTexture, LumenGI);
						});
				}
			}

			AddBeforeFogPostProcessMaterialPasses(GraphBuilder, *this, View, ViewContext.ViewIndex, SceneTextures);

			{
				FMobileDeferredFogPassParameters* PassParameters = GraphBuilder.AllocParameters<FMobileDeferredFogPassParameters>();
				PassParameters->View = PassSetup.View;
				PassParameters->Scene = PassSetup.Scene;
				PassParameters->MobileFog = CreateMobileFogUniformBuffer(GraphBuilder, View, ESceneTextureSetupMode::SceneDepth);
				PassParameters->LocalFogVolume = View.LocalFogVolumeViewData.UniformBuffer;
				PassParameters->LocalFogVolumeTileDrawIndirectBuffer = View.LocalFogVolumeViewData.GPUTileDrawIndirectBuffer;
				PassParameters->LocalFogVolumeTileDataTexture = View.LocalFogVolumeViewData.TileDataTextureArraySRV;
				PassParameters->LocalFogVolumeTileDataBuffer = View.LocalFogVolumeViewData.GPUTileDataBufferSRV;
				PassParameters->HalfResLocalFogVolumeViewSRV = View.LocalFogVolumeViewData.HalfResLocalFogVolumeViewSRV;
				PassParameters->HalfResLocalFogVolumeDepthSRV = View.LocalFogVolumeViewData.HalfResLocalFogVolumeDepthSRV;
				PassParameters->RenderTargets = PassSetup.RenderTargets;
				GraphBuilder.AddPass(
					RDG_EVENT_NAME("Fog"),
					PassParameters,
					ERDGPassFlags::Raster,
					[&HeightFogRenderer, &View, PassParameters](FRHICommandList& RHICmdList)
					{
						HeightFogRenderer.RenderFog(RHICmdList, View, PassParameters->Scene);
					});
			}
		}

		if (IsMobileDistortionBeforeTranslucency(ShaderPlatform) && ShouldRenderMobileDistortion(View))
		{
			RenderDistortion(GraphBuilder, View, SceneTextures.Color.Target, SceneTextures.Depth.Target);
		}
			
		const bool bRenderTranslucency = ShouldRenderMobileTranslucency(View, StandardTranslucencyPass, Views) && HasAnyDraw(View.ParallelMeshDrawCommandPasses[StandardTranslucencyMeshPass]);
		const bool bRenderSingleLayerWater = bShouldRenderSingleLayerWater && View.bHasSingleLayerWaterMaterial && HasAnyDraw(View.ParallelMeshDrawCommandPasses[EMeshPass::SingleLayerWaterPass]);
		ETranslucencyView TranslucencyViewsToRender = bRenderTranslucency ? GetTranslucencyViews(Views) : ETranslucencyView::None;
		const bool bIsCameraUnderWater = EnumHasAnyFlags(TranslucencyViewsToRender, ETranslucencyView::UnderWater);
		
		// - Above water : render water then translucencies
		// - Under water : render translucencies then water
		if (bIsCameraUnderWater && bRenderTranslucency)
		{
			RenderDeferredMultiPassTranslucency(GraphBuilder, View, SceneTextures, PassSetup, SceneDepthCopyTexture, bRenderSingleLayerWater, bIsCameraUnderWater);
		}
			
		if (bRenderSingleLayerWater)
		{
			RenderDeferredMultiPassSingleLayerWater(GraphBuilder, View, SceneTextures, BasePassTextures, InstanceCullingManager, PassSetup, SceneDepthCopyTexture);
		}

		if (!bIsCameraUnderWater && bRenderTranslucency)
		{
			RenderDeferredMultiPassTranslucency(GraphBuilder, View, SceneTextures, PassSetup, SceneDepthCopyTexture, bRenderSingleLayerWater, bIsCameraUnderWater);
		}
	}
}

void FMobileSceneRenderer::RenderMobileDebugViewMode(
	FRDGBuilder& GraphBuilder,
	FViewInfo& View,
	FSceneTextures& SceneTextures,
	FInstanceCullingManager& InstanceCullingManager,
	const FMobileDebugViewPassInputs& Inputs)
{
#if WITH_DEBUG_VIEW_MODES
	// The view mode compositor draws the view family's debug view mode, from the debug view pass.
	if (!ViewFamily.UseDebugViewPS() || UE::Renderer::DebugViewModes::IsBasePassReplacedByViewMode(ViewFamily))
	{
		return;
	}

	auto* Pass = View.ParallelMeshDrawCommandPasses[EMeshPass::DebugViewMode];
	if (!Pass)
	{
		return;
	}

	FRDGTextureRef SceneColorTexture = Inputs.SceneColor;
	if (!SceneColorTexture)
	{
		return;
	}
	FRDGTextureRef SceneColorResolveTexture = Inputs.SceneColorResolve;

	FMobileDebugViewPassParameters* PassParameters = GraphBuilder.AllocParameters<FMobileDebugViewPassParameters>();
	PassParameters->View = Inputs.View;
	PassParameters->DebugViewMode = CreateDebugViewModePassUniformBuffer(GraphBuilder, View, /*QuadOverdrawTexture=*/nullptr);
	// Shader-complexity output is additive over black; folding the clear into the load action avoids
	// an extra render-pass scope on tile GPUs.
	PassParameters->RenderTargets[0] = FRenderTargetBinding(SceneColorTexture, SceneColorResolveTexture, ERenderTargetLoadAction::EClear);
	if (FRDGTextureRef DummyDebugAux = CreateDummyDebugAuxTarget(GraphBuilder, View.GetShaderPlatform(), SceneColorTexture->Desc))
	{
		PassParameters->RenderTargets[1] = FRenderTargetBinding(DummyDebugAux, ERenderTargetLoadAction::ENoAction);
	}

	PassParameters->RenderTargets.DepthStencil = FDepthStencilBinding(
		SceneTextures.Depth.Target,
		ERenderTargetLoadAction::ELoad, ERenderTargetLoadAction::ELoad,
		FExclusiveDepthStencil::DepthRead_StencilRead);
	PassParameters->RenderTargets.MultiViewCount = Inputs.MultiViewCount;

	BuildMeshRenderingCommands(
			GraphBuilder, EMeshPass::DebugViewMode, View, Scene->GPUScene,
			InstanceCullingManager, PassParameters->InstanceCullingDrawParams);

	GraphBuilder.AddPass(
		RDG_EVENT_NAME("MobileDebugViewMode"),
		PassParameters,
		ERDGPassFlags::Raster,
		[&View, Pass, PassParameters](FRDGAsyncTask, FRHICommandList& RHICmdList)
		{
			RHICmdList.SetViewport(View.ViewRect.Min.X, View.ViewRect.Min.Y, 0, View.ViewRect.Max.X, View.ViewRect.Max.Y, 1);
			Pass->Draw(RHICmdList, &PassParameters->InstanceCullingDrawParams);
		});
#endif
}

void FMobileSceneRenderer::PostRenderBasePass(FRHICommandList& RHICmdList, FViewInfo& View)
{
	if (ViewFamily.ViewExtensions.Num() > 1)
	{
		CSV_SCOPED_TIMING_STAT_EXCLUSIVE(ViewExtensionPostRenderBasePass);
		QUICK_SCOPE_CYCLE_COUNTER(STAT_FMobileSceneRenderer_ViewExtensionPostRenderBasePass);
		for (int32 ViewExt = 0; ViewExt < ViewFamily.ViewExtensions.Num(); ++ViewExt)
		{
			ViewFamily.ViewExtensions[ViewExt]->PostRenderBasePassMobile_RenderThread(RHICmdList, View);
		}
	}
}

int32 FMobileSceneRenderer::ComputeNumOcclusionQueriesToBatch() const
{
	int32 NumQueriesForBatch = 0;
	for (int32 ViewIndex = 0; ViewIndex < Views.Num(); ViewIndex++)
	{
		const FViewInfo& View = Views[ViewIndex];
		const FSceneViewState* ViewState = GetSceneViewState(View);
#if !(UE_BUILD_SHIPPING || UE_BUILD_TEST)
		if (!ViewState || !ViewState->bIsFrozen)
#endif
		{
			NumQueriesForBatch += View.IndividualOcclusionQueries.GetNumBatchOcclusionQueries();
			NumQueriesForBatch += View.GroupedOcclusionQueries.GetNumBatchOcclusionQueries();
		}
	}
	
	return NumQueriesForBatch;
}

bool FMobileSceneRenderer::UsesShadowMask(EShaderPlatform ShaderPlatform, ERHIFeatureLevel::Type FeatureLevel, const FScene* Scene)
{
	extern bool SupportsDistanceFieldShadows(ERHIFeatureLevel::Type FeatureLevel, EShaderPlatform ShaderPlatform);

	static const auto CVarMobileSupportInsetShadows = IConsoleManager::Get().FindConsoleVariable(TEXT("r.Mobile.SupportInsetShadows"));
	const bool bInsetShadows = (CVarMobileSupportInsetShadows != nullptr && CVarMobileSupportInsetShadows->GetInt() != 0);
	if (MobileUsesShadowMaskTexture(ShaderPlatform) || bInsetShadows || SupportsDistanceFieldShadows(FeatureLevel, ShaderPlatform))
	{
		return true;
	}

	// Contact shadows of directional lights only exist in the shadow mask. Deferred shading that always runs lighting in its own pass can switch to it at runtime
	// FIXME: GL does not support writing to rg32f images, see RenderMobileScreenSpaceShadows
	if (Scene != nullptr && IsMobileDeferredShadingEnabled(ShaderPlatform) && !MobileAllowFramebufferFetch(ShaderPlatform) && !IsOpenGLPlatform(ShaderPlatform))
	{
		static const auto* ContactShadowsCVar = IConsoleManager::Get().FindTConsoleVariableDataInt(TEXT("r.ContactShadows"));
		if (ContactShadowsCVar == nullptr || ContactShadowsCVar->GetValueOnRenderThread() != 0)
		{
			const TConstArrayView<FLightSceneInfo*> MobileDirectionalLights = Scene->GetExtension<FDirectionalLightSceneExtension>().GetMobileDirectionalLights();
			for (const FLightSceneInfo* LightSceneInfo : MobileDirectionalLights)
			{
				if (LightSceneInfo != nullptr && LightSceneInfo->Proxy->CastsDynamicShadow() && LightSceneInfo->Proxy->GetContactShadowLength() > 0.0f)
				{
					return true;
				}
			}
		}
	}

	return false;
}

// Whether we need a separate render-passes for translucency, decals etc
bool FMobileSceneRenderer::RequiresMultiPass(int32 NumMSAASamples, EShaderPlatform ShaderPlatform)
{
	if (!MobileAllowFramebufferFetch(ShaderPlatform))
	{
		return true;
	}
	
	// Single pass when the platform can read the GBuffer tile-locally on the running device (subpass input, framebuffer or depth-stencil fetch)
	if (RHIIsTileLocalAccessAvailable(ShaderPlatform, GSupportsShaderFramebufferFetch || GSupportsShaderDepthStencilFetch))
	{
		return false;
	}

	// Only Vulkan, iOS and some GL can do a single pass deferred shading, otherwise multipass
	if (IsMobileDeferredShadingEnabled(ShaderPlatform))
	{
		return true;
	}
		
	// Always render LDR in single pass
	if (!IsMobileHDR() && !IsSimulatedPlatform(ShaderPlatform))
	{
		return false;
	}

	// MSAA depth can't be sampled or resolved, unless we are on PC (no vulkan)
	if (NumMSAASamples > 1 && !IsSimulatedPlatform(ShaderPlatform))
	{
		return false;
	}

	return true;
}

void FMobileSceneRenderer::UpdateDirectionalLightUniformBuffers(FRDGBuilder& GraphBuilder, const FViewInfo& View)
{
	if (CachedView == &View)
	{
		return;
	}
	CachedView = &View;

	AddPass(GraphBuilder, RDG_EVENT_NAME("UpdateDirectionalLightUniformBuffers"), [this, &View](FRHICommandListImmediate& RHICmdList)
	{
		const bool bRenderDirectionalLights = ViewFamily.EngineShowFlags.As<FLightingShowFlags>().Lighting && ViewFamily.EngineShowFlags.As<FLightingShowFlags>().DirectLighting && ViewFamily.EngineShowFlags.As<FLightingShowFlags>().DirectionalLights;
		const bool bDynamicShadows = ViewFamily.EngineShowFlags.As<FLightingShowFlags>().DynamicShadows;
		// Fill in the other entries based on the lights
		for (int32 ChannelIdx = 0; ChannelIdx < NUM_LIGHTING_CHANNELS; ChannelIdx++)
		{
			FMobileDirectionalLightShaderParameters Params;
			if (bRenderDirectionalLights)
			{
				SetupMobileDirectionalLightUniformParameters(*Scene, View, VisibleLightInfos, ChannelIdx, bDynamicShadows, Params);
			}
			Scene->UniformBuffers.MobileDirectionalLightUniformBuffers[ChannelIdx + 1].UpdateUniformBufferImmediate(RHICmdList, Params);
		}
	});
}

void FMobileSceneRenderer::UpdateSkyReflectionUniformBuffer(FRHICommandListBase& RHICmdList)
{
	const FReflectionEnvironmentSceneExtension& ReflectionEnvironment = Scene->GetExtension<FReflectionEnvironmentSceneExtension>();
	FSkyLightSceneProxy* SceneSkyLight = ReflectionEnvironment.GetSkyLight();
	FSkyLightSceneProxy* SkyLight = nullptr;
	if (SceneSkyLight
		&& 
		(
			(
				SceneSkyLight->ProcessedTexture && SceneSkyLight->ProcessedTexture->TextureRHI
				// Don't use skylight reflection if it is a static sky light for keeping coherence with PC.
				&& !SceneSkyLight->bHasStaticLighting
			)
			||
			ReflectionEnvironment.CanSampleSkyLightRealTimeCaptureData()
		))
	{
		SkyLight = SceneSkyLight;
	}

    // Make sure we don't try to use the skylight when doing a scene capture since it might contain uninitialized data
	if (ViewFamily.EngineShowFlags.As<FLightingShowFlags>().SkyLighting == 0 && Views.Num() > 0 && Views[0].bIsReflectionCapture)
	{
		SkyLight = nullptr;
	}

	FMobileReflectionCaptureShaderParameters Parameters;
	SetupMobileSkyReflectionUniformParameters(Scene, SkyLight, Parameters);
	Scene->UniformBuffers.MobileSkyReflectionUniformBuffer.UpdateUniformBufferImmediate(RHICmdList, Parameters);
}

class FPreTonemapMSAA_Mobile : public FGlobalShader
{
	DECLARE_SHADER_TYPE(FPreTonemapMSAA_Mobile, Global);

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters)
	{
		return IsMetalMobilePlatform(Parameters.Platform);
	}	

	FPreTonemapMSAA_Mobile() {}

public:
	FPreTonemapMSAA_Mobile(const ShaderMetaType::CompiledShaderInitializerType& Initializer)
		: FGlobalShader(Initializer)
	{
	}
};

IMPLEMENT_SHADER_TYPE(, FPreTonemapMSAA_Mobile,TEXT("/Engine/Private/PostProcessMobile.usf"),TEXT("PreTonemapMSAA_Mobile"),SF_Pixel);

void FMobileSceneRenderer::PreTonemapMSAA(FRHICommandList& RHICmdList, const FMinimalSceneTextures& SceneTextures)
{
	// iOS only
	bool bOnChipPP = GSupportsRenderTargetFormat_PF_FloatRGBA && GSupportsShaderFramebufferFetch &&	ViewFamily.EngineShowFlags.As<FPostProcessShowFlags>().PostProcessing;
	bool bOnChipPreTonemapMSAA = bOnChipPP && IsMetalMobilePlatform(ViewFamily.GetShaderPlatform()) && (NumMSAASamples > 1);
	if (!bOnChipPreTonemapMSAA || bGammaSpace)
	{
		return;
	}

	const FIntPoint TargetSize = SceneTextures.Config.Extent;

	const auto ShaderMap = GetGlobalShaderMap(ViewFamily.GetShaderPlatform());
	TShaderMapRef<FScreenVS> VertexShader(ShaderMap);
	TShaderMapRef<FPreTonemapMSAA_Mobile> PixelShader(ShaderMap);

	FGraphicsPipelineStateInitializer GraphicsPSOInit;
	RHICmdList.ApplyCachedRenderTargets(GraphicsPSOInit);
	GraphicsPSOInit.BlendState = TStaticBlendState<CW_RGBA, BO_Add, BF_One, BF_Zero, BO_Add, BF_One, BF_Zero, CW_NONE>::GetRHI();
	GraphicsPSOInit.RasterizerState = TStaticRasterizerState<>::GetRHI();
	GraphicsPSOInit.DepthStencilState = TStaticDepthStencilState<false, CF_Always>::GetRHI();

	GraphicsPSOInit.BoundShaderState.VertexDeclarationRHI = GFilterVertexDeclaration.VertexDeclarationRHI;
	GraphicsPSOInit.BoundShaderState.VertexShaderRHI = VertexShader.GetVertexShader();
	GraphicsPSOInit.BoundShaderState.PixelShaderRHI = PixelShader.GetPixelShader();
	GraphicsPSOInit.PrimitiveType = PT_TriangleList;

	SetGraphicsPipelineState(RHICmdList, GraphicsPSOInit, 0);

	RHICmdList.SetViewport(0, 0, 0.0f, TargetSize.X, TargetSize.Y, 1.0f);

	DrawRectangle(
		RHICmdList,
		0, 0,
		TargetSize.X, TargetSize.Y,
		0, 0,
		TargetSize.X, TargetSize.Y,
		TargetSize,
		TargetSize,
		VertexShader,
		EDRF_UseTriangleOptimization);
}

EMobileHZBRequesters FMobileSceneRenderer::GetHZBRequesters(TArrayView<FViewInfo> InViews) const
{
	EMobileHZBRequesters Requesters = EMobileHZBRequesters::None;

	if (DoesMobileAmbientOcclusionRequireHZB(Scene, InViews))
	{
		Requesters |= EMobileHZBRequesters::AmbientOcclusion;
	}

	// Instance occlusion culling requires HZB
	if (FInstanceCullingContext::IsOcclusionCullingEnabled())
	{
		Requesters |= EMobileHZBRequesters::InstanceOcclusionCulling;
	}

	// Mobile SSR requests HZB
	for (const FViewInfo& View : InViews)
	{
		if (IsMobileSSREnabled(View))
		{
			Requesters |= EMobileHZBRequesters::ScreenSpaceReflections;
			break;
		}
	}

	return Requesters;
}

void FMobileSceneRenderer::RenderHZB(FRDGBuilder& GraphBuilder, FRDGTextureRef SceneDepthTexture)
{
	RDG_EVENT_SCOPE_STAT(GraphBuilder, HZB, "HZB");

	if (!HasBeenProduced(SceneDepthTexture))
	{
		return;
	}

	for (int32 ViewIndex = 0; ViewIndex < Views.Num(); ViewIndex++)
	{
		FViewInfo& View = Views[ViewIndex];
		if (View.ShouldRenderView())
		{
			RDG_GPU_MASK_SCOPE(GraphBuilder, View.GPUMask);
			{
				// Mobile builds the furthest HZB only, without async compute or froxels.
				FHZBInputs HZBInputs;
				HZBInputs.SceneDepth = SceneDepthTexture;
				HZBInputs.ViewRect = GetHZBViewRect(View);
				HZBInputs.FeatureLevel = View.GetFeatureLevel();
				HZBInputs.ShaderPlatform = View.GetShaderPlatform();
				HZBInputs.ViewIndex = ViewIndex;
				HZBInputs.FurthestName = TEXT("MobileHZBFurthest");

				const FHZBOutputs HZBOutputs = AddHZBPasses(GraphBuilder, HZBInputs);

				View.HZBMipmap0Size = HZBOutputs.Mip0Size;
				View.HZB = HZBOutputs.Furthest;

				if (View.ViewState)
				{
					if (FInstanceCullingContext::IsOcclusionCullingEnabled() || (AreMobileScreenSpaceReflectionsEnabled(ShaderPlatform) && !bIsFullDepthPrepassEnabled))
					{
						GraphBuilder.QueueTextureExtraction(HZBOutputs.Furthest, &View.ViewState->PrevFrameViewInfo.HZB);
					}
					else
					{
						View.ViewState->PrevFrameViewInfo.HZB = nullptr;
					}
				}
			}

			if (Scene->InstanceCullingOcclusionQueryRenderer && View.ViewState)
			{
				// Render per-instance occlusion queries and save the mask to interpret results on the next frame
				const uint32 OcclusionQueryMaskForThisView = Scene->InstanceCullingOcclusionQueryRenderer->Render(GraphBuilder, Scene->GPUScene, View);
				View.ViewState->PrevFrameViewInfo.InstanceOcclusionQueryMask = OcclusionQueryMaskForThisView;
			}
		}
	}
}

bool FMobileSceneRenderer::AllowSimpleLights() const
{
	return FSceneRenderer::AllowSimpleLights() && bSupportsSimpleLights;
}
