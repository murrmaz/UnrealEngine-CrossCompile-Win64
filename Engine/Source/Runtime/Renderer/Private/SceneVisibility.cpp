// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "SceneVisibility.h"
#include "ShowFlags/DebugShowFlags.h"
#include "ShowFlags/PrimitiveShowFlags.h"
#include "ShowFlags/ViewModeShowFlags.h"
#include "ShowFlags/EditorShowFlags.h"
#include "SceneVisibilityPrivate.h"
#include "Algo/AnyOf.h"
#include "AutomaticViewMipBias.h"
#include "FogRendering.h"
#include "ReflectionEnvironmentSceneExtension.h"
#include "Components/ReflectionCaptureComponent.h"
#include "AmbientLightingVolumeSceneProxy.h"
#include "IndirectLightingSceneExtension.h"
#include "VolumetricLightmapSceneExtension.h"
#include "StaticMeshes/StaticMeshSceneExtension.h"
#include "InstanceCulling/InstanceLODOverrides.h"
#include "Skinning/SkinningCacheTypes.h"
#include "Skinning/SkinningSceneExtension.h"
#include "CoreMinimal.h"
#include "ComputeWorkerInterface.h"
#include "ComputeTaskSceneExtension.h"
#include "HAL/ThreadSafeCounter.h"
#include "Stats/Stats.h"
#include "Misc/MemStack.h"
#include "HAL/IConsoleManager.h"
#include "Misc/App.h"
#include "WorldSizeDefines.h"
#include "EngineStats.h"
#include "RHIDefinitions.h"
#include "SceneTypes.h"
#include "SceneInterface.h"
#include "RendererInterface.h"
#include "PrimitiveViewRelevance.h"
#include "Materials/Material.h"
#include "MaterialShared.h"
#include "PrimitiveDrawingUtils.h"
#include "ScenePrivateBase.h"
#include "PostProcess/SceneRenderTargets.h"
#include "SceneCore.h"
#include "SceneOcclusion.h"
#include "LightSceneInfo.h"
#include "SceneRendering.h"
#include "DeferredShadingRenderer.h"
#include "CapsuleShadowRendering.h"
#include "DynamicPrimitiveDrawing.h"
#include "FXSystem.h"
#include "PostProcess/PostProcessing.h"
#include "PathTracing.h"
#include "SceneView.h"
#include "SkyAtmosphereRendering.h"
#include "Engine/LODActor.h"
#include "GPUScene.h"
#include "LODHierarchySceneExtension.h"
#include "TranslucentRendering.h"
#include "TranslucentLighting.h"
#include "FrontLayerTranslucency.h"
#include "OIT/AVBOIT.h"
#include "OIT/AVBOITExtinctionPass.h"
#include "OIT/AVBOITFrontLayerPass.h"
#include "Async/ParallelFor.h"
#include "HairStrands/HairStrandsRendering.h"
#include "HairStrands/HairStrandsData.h"
#include "HairStrands/HairStrandsSceneExtension.h"
#include "Lights/RectLightSceneProxy.h"
#include "Math/Halton.h"
#include "ProfilingDebugging/CountersTrace.h"
#include "Algo/Unique.h"
#include "InstanceCulling/InstanceCullingManager.h"
#include "InstanceCulling/InstanceCullingOcclusionQuery.h"
#include "PostProcess/TemporalAA.h"
#include "RayTracing/RayTracingInstanceCulling.h"
#include "RayTracing/RayTracing.h"
#include "RayTracing/RayTracingSceneExtension.h"
#include "HeterogeneousVolumes/HeterogeneousVolumes.h"

#include "SceneViewExtension.h"
#include "RenderCore.h"
#include "CachedSystemScalabilityCVars.h"
#include "Engine/Engine.h"
#include "VT/VirtualTextureSystem.h"
#include "NaniteSceneProxy.h"
#include "Nanite/NaniteMaterialsSceneExtension.h"
#include "PrimitiveOctreeExtension.h"
#include "ViewDebug.h"
#include "Decals/DecalRenderingCommon.h"
#include "Decals/DecalRendering.h"
#include "SceneCulling/SceneCullingRenderer.h"
#include "VelocityRendering.h"
#include "DebugViewModeRendering.h"
#include "SceneViewState.h"

bool GDistanceCullToSphereEdge = true;
static FAutoConsoleVariableRef CVarDistanceCullToSphereEdge(
	TEXT("r.DistanceCullToSphereEdge"),
	GDistanceCullToSphereEdge,
	TEXT("If true frustum cull will check distance to bounding sphere edge rather than origin."),
	ECVF_RenderThreadSafe
);

static float GWireframeCullThreshold = 5.0f;
static FAutoConsoleVariableRef CVarWireframeCullThreshold(
	TEXT("r.WireframeCullThreshold"),
	GWireframeCullThreshold,
	TEXT("Threshold below which objects in ortho wireframe views will be culled."),
	ECVF_RenderThreadSafe
	);

float GMinScreenRadiusForLights = 0.03f;
static FAutoConsoleVariableRef CVarMinScreenRadiusForLights(
	TEXT("r.MinScreenRadiusForLights"),
	GMinScreenRadiusForLights,
	TEXT("Threshold below which lights will be culled."),
	ECVF_RenderThreadSafe
	);

float GMinScreenRadiusForDepthPrepass = 0.03f;
static FAutoConsoleVariableRef CVarMinScreenRadiusForDepthPrepass(
	TEXT("r.MinScreenRadiusForDepthPrepass"),
	GMinScreenRadiusForDepthPrepass,
	TEXT("Threshold below which meshes will be culled from depth only pass."),
	ECVF_RenderThreadSafe
	);

static TAutoConsoleVariable<int32> CVarTemporalAASamples(
	TEXT("r.TemporalAASamples"),
	8,
	TEXT("Number of jittered positions for temporal AA (4, 8=default, 16, 32, 64)."),
	ECVF_RenderThreadSafe);

static TAutoConsoleVariable<int32> CVarTemporalAAScaleSamples(
	TEXT("r.TemporalAAScaleSamples"),
	1,
	TEXT("Whether or not to scale the number of jittered positions for temporal AA when upsampling to maintain a consistent density."),
	ECVF_RenderThreadSafe);

static TAutoConsoleVariable<int32> CVarInvertTemporalJitterX(
	TEXT("r.InvertTemporalJitterX"),
	0,
	TEXT("Whether or not to invert the X value of jittered positions for temporal AA."),
	ECVF_RenderThreadSafe);

static TAutoConsoleVariable<int32> CVarInvertTemporalJitterY(
	TEXT("r.InvertTemporalJitterY"),
	0,
	TEXT("Whether or not to invert the Y value of jittered positions for temporal AA."),
	ECVF_RenderThreadSafe);

int32 GOcclusionFeedback_Enable = 0;
static FAutoConsoleVariableRef CVarOcclusionFeedback_Enable(
	TEXT("r.OcclusionFeedback.Enable"),
	GOcclusionFeedback_Enable,
	TEXT("Whether to enable occlusion system based on a rendering feedback. Currently works only with a mobile rendering\n"),
	ECVF_RenderThreadSafe
);

static TAutoConsoleVariable<int32> CVarOcclusionFeedbackVisibleTestPeriod(
	TEXT("r.OcclusionFeedback.VisibleTestPeriod"),
	1,
	TEXT("Occlusion feedback only: re-test stably visible primitives every N frames (staggered by primitive id) instead of every frame.\n")
	TEXT("Occluded primitives are still tested every frame, so objects can never pop in late; a primitive becoming occluded is drawn up to N-1 extra frames.\n")
	TEXT(" 1: test every frame (default)\n")
	TEXT(" 2-8: test stably visible primitives every N frames (clamped to 8)"),
	ECVF_RenderThreadSafe
);

static TAutoConsoleVariable<bool> CVarOcclusionHistoryIdCache(
	TEXT("r.Visibility.OcclusionHistoryIdCache"),
	true,
	TEXT("Cache each primitive's element id into the occlusion history set to avoid a hashed find per primitive per frame.\n")
	TEXT("Cached ids are validated on use, so this does not affect culling results."),
	ECVF_RenderThreadSafe
);

static int32 GAllowSubPrimitiveQueries = 1;
static FAutoConsoleVariableRef CVarAllowSubPrimitiveQueries(
	TEXT("r.AllowSubPrimitiveQueries"),
	GAllowSubPrimitiveQueries,
	TEXT("Enables sub primitive queries, currently only used by hierarchical instanced static meshes. 1: Enable, 0 Disabled. When disabled, one query is used for the entire proxy."),
	ECVF_RenderThreadSafe
	);

RENDERER_API TAutoConsoleVariable<float> CVarStaticMeshLODDistanceScale(
	TEXT("r.StaticMeshLODDistanceScale"),
	1.0f,
	TEXT("Scale factor for the distance used in computing discrete LOD for static meshes. (defaults to 1)\n")
	TEXT("(higher values make LODs transition earlier, e.g., 2 is twice as fast / half the distance)"),
	ECVF_Scalability | ECVF_RenderThreadSafe);

static TAutoConsoleVariable<float> CVarAutomaticViewMipBiasMin(
	TEXT("r.ViewTextureMipBias.Min"),
	-2.0f,
	TEXT("Automatic view mip bias's minimum value (default to -2)."),
	ECVF_RenderThreadSafe);

static TAutoConsoleVariable<float> CVarAutomaticViewMipBiasOffset(
	TEXT("r.ViewTextureMipBias.Offset"),
	-0.3f,
	TEXT("Automatic view mip bias's constant offset (default to -0.3)."),
	ECVF_RenderThreadSafe);

static TAutoConsoleVariable<int32> CVarAutomaticViewMipBiasQuantization(
	TEXT("r.ViewTextureMipBias.Quantization"),
	1024,
	TEXT("Quantization step count to use for automatic view mip bias, measured between -4.0f and 4.0f.\n")
	TEXT("Lowering this can significantly reduce unique sampler states when Dynamic Resolution is active."),
	ECVF_RenderThreadSafe);

static int32 GILCUpdatePrimTaskEnabled = 1;

static FAutoConsoleVariableRef CVarILCUpdatePrimitivesTask(
	TEXT("r.Cache.UpdatePrimsTaskEnabled"),
	GILCUpdatePrimTaskEnabled,
	TEXT("Enable threading for ILC primitive update.  Will overlap with the rest the end of InitViews."),
	ECVF_RenderThreadSafe
	);

int32 GEarlyInitDynamicShadows = 1;
static FAutoConsoleVariableRef CVarEarlyInitDynamicShadows(
	TEXT("r.EarlyInitDynamicShadows"),
	GEarlyInitDynamicShadows,
	TEXT("Starts shadow culling tasks earlier in the frame."),
	ECVF_RenderThreadSafe
);

static int32 GFramesNotOcclusionTestedToExpandBBoxes = 5;
static FAutoConsoleVariableRef CVarFramesNotOcclusionTestedToExpandBBoxes(
	TEXT("r.GFramesNotOcclusionTestedToExpandBBoxes"),
	GFramesNotOcclusionTestedToExpandBBoxes,
	TEXT("If we don't occlusion test a primitive for this many frames, then we expand the BBox when we do occlusion test it for a few frames. See also r.ExpandNewlyOcclusionTestedBBoxesAmount, r.FramesToExpandNewlyOcclusionTestedBBoxes"),
	ECVF_RenderThreadSafe
);

static int32 GFramesToExpandNewlyOcclusionTestedBBoxes = 2;
static FAutoConsoleVariableRef CVarFramesToExpandNewlyOcclusionTestedBBoxes(
	TEXT("r.FramesToExpandNewlyOcclusionTestedBBoxes"),
	GFramesToExpandNewlyOcclusionTestedBBoxes,
	TEXT("If we don't occlusion test a primitive for r.GFramesNotOcclusionTestedToExpandBBoxes frames, then we expand the BBox when we do occlusion test it for this number of frames. See also r.GFramesNotOcclusionTestedToExpandBBoxes, r.ExpandNewlyOcclusionTestedBBoxesAmount"),
	ECVF_RenderThreadSafe
);

static float GExpandNewlyOcclusionTestedBBoxesAmount = 0.0f;
static FAutoConsoleVariableRef CVarExpandNewlyOcclusionTestedBBoxesAmount(
	TEXT("r.ExpandNewlyOcclusionTestedBBoxesAmount"),
	GExpandNewlyOcclusionTestedBBoxesAmount,
	TEXT("If we don't occlusion test a primitive for r.GFramesNotOcclusionTestedToExpandBBoxes frames, then we expand the BBox when we do occlusion test it for a few frames by this amount. See also r.FramesToExpandNewlyOcclusionTestedBBoxes, r.GFramesNotOcclusionTestedToExpandBBoxes."),
	ECVF_RenderThreadSafe
);

static float GExpandAllTestedBBoxesAmount = 0.0f;
static FAutoConsoleVariableRef CVarExpandAllTestedBBoxesAmount(
	TEXT("r.ExpandAllOcclusionTestedBBoxesAmount"),
	GExpandAllTestedBBoxesAmount,
	TEXT("Amount to expand all occlusion test bounds by.\n")
	TEXT("This variable can be applied in conjunction with r.ExpandNewlyOcclusionTestedBBoxesScreenSpace and r.ExpandAllOcclusionTestedBBoxesScreenSpace. This variable always applies before those two.\n"),
	ECVF_RenderThreadSafe
);

// TODO: UE-273143 This is the start of a significant refactor in the way that objects get culled.
// The previous implementation took cvars to determine how much all bounding boxes should expand in world space.
// The current implementation extends this to expand by a screen space amount (in pixels).
// The idealized ultimate solution would take into account camera positional and/or angular velocity, over the previous n frames,
// and extrapolate to determine the size at which bboxes should expand (in the event that they are likely to become unoccluded in the next m frames).

static float GExpandNewlyOcclusionTestedBBoxesScreenSpace = 0.0f;
static FAutoConsoleVariableRef CVarExpandNewlyOcclusionTestedBBoxesScreenSpace(
	TEXT("r.ExpandNewlyOcclusionTestedBBoxesScreenSpace"),
	GExpandNewlyOcclusionTestedBBoxesScreenSpace,
	TEXT("If we don't occlusion test a primitive for r.GFramesNotOcclusionTestedToExpandBBoxes frames, then we expand the BBox when we do occlusion test it for a few frames by this amount. See also r.FramesToExpandNewlyOcclusionTestedBBoxes, r.GFramesNotOcclusionTestedToExpandBBoxes."),
	ECVF_RenderThreadSafe
);

static float GExpandAllTestedBBoxesScreenSpace = 0.0f;
static FAutoConsoleVariableRef CVarExpandAllTestedBBoxesScreenSpace(
	TEXT("r.ExpandAllOcclusionTestedBBoxesScreenSpace"),
	GExpandAllTestedBBoxesScreenSpace,
	TEXT("Screen space amount in pixels to increase the occlusion test of BBoxes by.\n")
	TEXT("This variable can be applied in conjunction with r.ExpandNewlyOcclusionTestedBBoxesAmount and r.ExpandAllOcclusionTestedBBoxesAmount. This variable always applies after those two.\n"),
	ECVF_RenderThreadSafe
);

static float GNeverOcclusionTestDistance = 0.0f;
static FAutoConsoleVariableRef CVarNeverOcclusionTestDistance(
	TEXT("r.NeverOcclusionTestDistance"),
	GNeverOcclusionTestDistance,
	TEXT("When the distance between the viewpoint and the bounding sphere center is less than this, never occlusion cull."),
	ECVF_RenderThreadSafe | ECVF_Scalability
);

static int32 GForceSceneHasDecals = 0;
static FAutoConsoleVariableRef CVarForceSceneHasDecals(
	TEXT("r.ForceSceneHasDecals"),
	GForceSceneHasDecals,
	TEXT("Whether to always assume that scene has decals, so we don't switch depth state conditionally. This can significantly reduce total number of PSOs at a minor GPU cost."),
	ECVF_RenderThreadSafe
);

static float GCameraCutTranslationThreshold = 10000.0f;
static FAutoConsoleVariableRef CVarCameraCutTranslationThreshold(
	TEXT("r.CameraCutTranslationThreshold"),
	GCameraCutTranslationThreshold,
	TEXT("The maximum camera translation disatance in centimeters allowed between two frames before a camera cut is automatically inserted."),
	ECVF_RenderThreadSafe
);

float GOverlayMaterialMaxDrawDistanceOverride = 0.0f;
static FAutoConsoleVariableRef CVarGMaterialOverlayMaxDistanceOverride(
	TEXT("r.OverlayMaterialMaxDrawDistanceOverride"),
	GOverlayMaterialMaxDrawDistanceOverride,
	TEXT("Override the max draw distance for an Overlay Material. Any value greater than 0 will trigger the override."),
	ECVF_RenderThreadSafe
);

/** Distance fade cvars */
static int32 GDisableLODFade = false;
static FAutoConsoleVariableRef CVarDisableLODFade( TEXT("r.DisableLODFade"), GDisableLODFade, TEXT("Disable fading for distance culling"), ECVF_RenderThreadSafe );

static float GFadeTime = 0.25f;
static FAutoConsoleVariableRef CVarLODFadeTime( TEXT("r.LODFadeTime"), GFadeTime, TEXT("How long LOD takes to fade (in seconds)."), ECVF_RenderThreadSafe );

static float GDistanceFadeMaxTravel = 1000.0f;
static FAutoConsoleVariableRef CVarDistanceFadeMaxTravel( TEXT("r.DistanceFadeMaxTravel"), GDistanceFadeMaxTravel, TEXT("Max distance that the player can travel during the fade time."), ECVF_RenderThreadSafe );

extern int32 GVisibilitySkipAlwaysVisible;

static int32 GVisibilityTaskSchedule = 1;
static FAutoConsoleVariableRef CVarVisibilityTaskSchedule(
	TEXT("r.Visibility.TaskSchedule"),
	GVisibilityTaskSchedule,
	TEXT("Controls how the visibility task graph is scheduled.")
	TEXT("0: Work is primarily done on the render thread with the potential for parallel help;")
	TEXT("1: Work is done on an async task graph (if supported by platform);"),
	ECVF_RenderThreadSafe
);

static int32 GFrustumCullNumPrimitivesPerTask = 0;
static FAutoConsoleVariableRef CVarFrustumCullNumPrimitivesPerTask(
	TEXT("r.Visibility.FrustumCull.NumPrimitivesPerTask"),
	GFrustumCullNumPrimitivesPerTask,
	TEXT("Assigns a fixed number of primitives for each frustum cull task.")
	TEXT(" 0: Automatic;")
	TEXT(">0: Fixed number of primitives per task (clamped to fixed limits);"),
	ECVF_RenderThreadSafe
);

static bool GFrustumCullEnabled = true;
static FAutoConsoleVariableRef CVarFrustumCullEnable(
	TEXT("r.Visibility.FrustumCull.Enabled"),
	GFrustumCullEnabled,
	TEXT("Enables frustum culling."),
	ECVF_RenderThreadSafe
);

static bool GFrustumCullUseOctree = false;
static FAutoConsoleVariableRef CVarFrustumCullUseOctree(
	TEXT("r.Visibility.FrustumCull.UseOctree"),
	GFrustumCullUseOctree,
	TEXT("Use the octree for visibility calculations."),
	ECVF_RenderThreadSafe
);

static bool GFrustumCullUseSphereTestFirst = false;
static FAutoConsoleVariableRef CVarFrustumCullUseSphereTestFirst(
	TEXT("r.Visibility.FrustumCull.UseSphereTestFirst"),
	GFrustumCullUseSphereTestFirst,
	TEXT("Performance tweak. Uses a sphere cull before and in addition to a box for frustum culling."),
	ECVF_RenderThreadSafe
);

static bool GFrustumCullUseFastIntersect = true;
static FAutoConsoleVariableRef CVarFrustumCullUseFastIntersect(
	TEXT("r.Visibility.FrustumCull.UseFastIntersect"),
	GFrustumCullUseFastIntersect,
	TEXT("Use optimized 8 plane fast intersection code if we have 8 permuted planes."),
	ECVF_RenderThreadSafe
);

static int32 GOcclusionCullMaxQueriesPerTask = 0;
static FAutoConsoleVariableRef CVarOcclusionCullMaxQueriesPerTask(
	TEXT("r.Visibility.OcclusionCull.MaxQueriesPerTask"),
	GOcclusionCullMaxQueriesPerTask,
	TEXT("Assigns a fixed number of occlusion queries for each occlusion cull task.")
	TEXT(" 0: Automatic;")
	TEXT(">0: Fixed number of occlusion queries per task;"),
	ECVF_RenderThreadSafe
);

static int32 GNumDynamicMeshElementTasks = 4;
static FAutoConsoleVariableRef CVarNumDynamicMeshElementTasks(
	TEXT("r.Visibility.DynamicMeshElements.NumMainViewTasks"),
	GNumDynamicMeshElementTasks,
	TEXT("Controls the number of gather dynamic mesh elements tasks to run asynchronously during view visibility."),
	ECVF_RenderThreadSafe
);

inline uint32 GetNumDynamicMeshElementTasks()
{
	if (!IsParallelGatherDynamicMeshElementsEnabled())
	{
		return 0;
	}

	return FMath::Clamp<int32>(GNumDynamicMeshElementTasks, 0, LowLevelTasks::FScheduler::Get().GetNumWorkers());
}

static bool GOcclusionCullEnabled = true;
static FAutoConsoleVariableRef CVarOcclusionCullEnable(
	// TODO: Move to r.Visibility.OcclusionCull.Enable. Still several explicit references.
	TEXT("r.AllowOcclusionQueries"),
	GOcclusionCullEnabled,
	TEXT("Enables hardware occlusion culling."),
	ECVF_RenderThreadSafe
);

bool DoOcclusionQueries(const FSceneViewFamily& ViewFamily)
{
	return GOcclusionCullEnabled && !ViewFamily.EngineShowFlags.As<FDebugShowFlags>().DisableOcclusionQueries;
}

static int32 GRelevanceNumPrimitivesPerPacket = 0;
static FAutoConsoleVariableRef CVarRelevanceNumPrimitivesPerPacket(
	TEXT("r.Visibility.Relevance.NumPrimitivesPerPacket"),
	GRelevanceNumPrimitivesPerPacket,
	TEXT("Assigns a fixed number of primitives for each relevance packet.")
	TEXT(" 0: Automatic;")
	TEXT(">0: Fixed number of primitives per packet (clamped to fixed limits);"),
	ECVF_RenderThreadSafe
);

float GLightMaxDrawDistanceScale = 1.0f;
static FAutoConsoleVariableRef CVarLightMaxDrawDistanceScale(
	TEXT("r.LightMaxDrawDistanceScale"),
	GLightMaxDrawDistanceScale,
	TEXT("Scale applied to the MaxDrawDistance of lights.  Useful for fading out local lights more aggressively on some platforms."),
	ECVF_Scalability | ECVF_RenderThreadSafe
);

#if !UE_BUILD_SHIPPING

static TAutoConsoleVariable<int32> CVarTAADebugOverrideTemporalIndex(
	TEXT("r.TemporalAA.Debug.OverrideTemporalIndex"), -1,
	TEXT("Override the temporal index for debugging purposes."),
	ECVF_RenderThreadSafe);

static TAutoConsoleVariable<float> CVarFreezeTemporalSequences(
	TEXT("r.Test.FreezeTemporalSequences"), 0,
	TEXT("Freezes all temporal sequences."),
	ECVF_RenderThreadSafe);

static TAutoConsoleVariable<float> CVarFreezeTemporalHistories(
	TEXT("r.Test.FreezeTemporalHistories"), 0,
	TEXT("Freezes all temporal histories as well as the temporal sequence."),
	ECVF_RenderThreadSafe);

static TAutoConsoleVariable<float> CVarFreezeTemporalHistoriesProgress(
	TEXT("r.Test.FreezeTemporalHistories.Progress"), 0,
	TEXT("Progress the temporal histories by one frame when modified."),
	ECVF_RenderThreadSafe);

#endif

TRACE_DECLARE_INT_COUNTER(Scene_Visibility_NumProcessedPrimitives, TEXT("Scene/Visibility/NumProcessedPrimitives"));
TRACE_DECLARE_INT_COUNTER(Scene_Visibility_FrustumCull_NumCulledPrimitives, TEXT("Scene/Visibility/FrustumCull/NumCulledPrimitives"));
TRACE_DECLARE_INT_COUNTER(Scene_Visibility_FrustumCull_NumPrimitivesPerTask, TEXT("Scene/Visibility/FrustumCull/NumPrimitivesPerTask"));
TRACE_DECLARE_INT_COUNTER(Scene_Visibility_OcclusionCull_NumTestedQueries, TEXT("Scene/Visibility/OcclusionCull/NumTestedQueries"));
TRACE_DECLARE_INT_COUNTER(Scene_Visibility_OcclusionCull_NumCulledPrimitives, TEXT("Scene/Visibility/OcclusionCull/NumCulledPrimitives"));
TRACE_DECLARE_INT_COUNTER(Scene_Visibility_Relevance_NumPrimitivesPerPacket, TEXT("Scene/Visibility/Relevance/NumPrimitivesPerPacket"));
TRACE_DECLARE_INT_COUNTER(Scene_Visibility_Relevance_NumPrimitivesProcessed, TEXT("Scene/Visibility/Relevance/NumPrimitivesProcessed"));

///////////////////////////////////////////////////////////////////////////////

IVisibilityTaskData* LaunchVisibilityTasks(FRHICommandListImmediate& RHICmdList, FSceneRenderer& SceneRenderer, const UE::Tasks::FTask& BeginInitVisibilityPrerequisites)
{
	FVisibilityTaskData* TaskData = SceneRenderer.Allocator.Create<FVisibilityTaskData>(RHICmdList, SceneRenderer);
	TaskData->LaunchVisibilityTasks(BeginInitVisibilityPrerequisites);
	return TaskData;
}

///////////////////////////////////////////////////////////////////////////////

bool FViewInfo::IsDistanceCulled( float DistanceSquared, float MinDrawDistance, float InMaxDrawDistance, const FPrimitiveSceneInfo* PrimitiveSceneInfo)
{
	bool bMayBeFading;
	bool bFadingIn;
	bool bDistanceCulled = IsDistanceCulled_AnyThread(DistanceSquared, MinDrawDistance, InMaxDrawDistance, PrimitiveSceneInfo, bMayBeFading, bFadingIn);

	if (bMayBeFading)
	{
		bDistanceCulled = UpdatePrimitiveFadingState(PrimitiveSceneInfo, bFadingIn);
	}

	return bDistanceCulled;
}

bool FViewInfo::IsDistanceCulled_AnyThread(float DistanceSquared, float InMinDrawDistance, float InMaxDrawDistance, const FPrimitiveSceneInfo* PrimitiveSceneInfo, bool& bOutMayBeFading, bool& bOutFadingIn) const
{
	const float MaxDrawDistanceScale = GetCachedScalabilityCVars().ViewDistanceScale;
	const float FadeRadius = GDisableLODFade ? 0.0f : GDistanceFadeMaxTravel;
	const float MaxDrawDistance = InMaxDrawDistance * MaxDrawDistanceScale;
	const float MinDrawDistance = InMinDrawDistance * MaxDrawDistanceScale;

	bool bHasMaxDrawDistance = InMaxDrawDistance != FLT_MAX;
	bool bHasMinDrawDistance = InMinDrawDistance > 0;
	bOutMayBeFading = false;


	if (!bHasMaxDrawDistance && !bHasMinDrawDistance)
	{
		return false;
	}

	// If cull distance is disabled, always show (except foliage)
	if (Family->EngineShowFlags.As<FPrimitiveShowFlags>().DistanceCulledPrimitives && !PrimitiveSceneInfo->Proxy->IsDetailMesh())
	{
		return false;
	}

	// The primitive is always culled if it exceeds the max fade distance.
	if ((bHasMaxDrawDistance && DistanceSquared > FMath::Square(MaxDrawDistance + FadeRadius)) || (bHasMinDrawDistance && DistanceSquared < FMath::Square(MinDrawDistance)))
	{
		return true;
	}

	const bool bDistanceCulled = bHasMaxDrawDistance && (DistanceSquared > FMath::Square(MaxDrawDistance));
	const bool bMayBeFading = bHasMaxDrawDistance && (DistanceSquared > FMath::Square(MaxDrawDistance - FadeRadius));

	if (!GDisableLODFade && bMayBeFading && State != NULL && !bDisableDistanceBasedFadeTransitions && PrimitiveSceneInfo->Proxy->IsUsingDistanceCullFade())
	{
		// Don't update primitive fading state yet because current thread may be not render thread
		bOutMayBeFading = true;
		bOutFadingIn = !bDistanceCulled;
	}

	return bDistanceCulled && !bOutMayBeFading;
}

inline bool IntersectBox8Plane(const FVector& InOrigin, const FVector& InExtent, const FPlane*PermutedPlanePtr)
{
	// this removes a lot of the branches as we know there's 8 planes
	// copied directly out of ConvexVolume.cpp
	const VectorRegister Origin = VectorLoadFloat3(&InOrigin);
	const VectorRegister Extent = VectorLoadFloat3(&InExtent);

	const VectorRegister PlanesX_0 = VectorLoadAligned(&PermutedPlanePtr[0]);
	const VectorRegister PlanesY_0 = VectorLoadAligned(&PermutedPlanePtr[1]);
	const VectorRegister PlanesZ_0 = VectorLoadAligned(&PermutedPlanePtr[2]);
	const VectorRegister PlanesW_0 = VectorLoadAligned(&PermutedPlanePtr[3]);

	const VectorRegister PlanesX_1 = VectorLoadAligned(&PermutedPlanePtr[4]);
	const VectorRegister PlanesY_1 = VectorLoadAligned(&PermutedPlanePtr[5]);
	const VectorRegister PlanesZ_1 = VectorLoadAligned(&PermutedPlanePtr[6]);
	const VectorRegister PlanesW_1 = VectorLoadAligned(&PermutedPlanePtr[7]);

	// Splat origin into 3 vectors
	VectorRegister OrigX = VectorReplicate(Origin, 0);
	VectorRegister OrigY = VectorReplicate(Origin, 1);
	VectorRegister OrigZ = VectorReplicate(Origin, 2);
	// Splat the already abs Extent for the push out calculation
	VectorRegister AbsExtentX = VectorReplicate(Extent, 0);
	VectorRegister AbsExtentY = VectorReplicate(Extent, 1);
	VectorRegister AbsExtentZ = VectorReplicate(Extent, 2);

	// Calculate the distance (x * x) + (y * y) + (z * z) - w
	VectorRegister DistX_0 = VectorMultiply(OrigX, PlanesX_0);
	VectorRegister DistY_0 = VectorMultiplyAdd(OrigY, PlanesY_0, DistX_0);
	VectorRegister DistZ_0 = VectorMultiplyAdd(OrigZ, PlanesZ_0, DistY_0);
	VectorRegister Distance_0 = VectorSubtract(DistZ_0, PlanesW_0);
	// Now do the push out FMath::Abs(x * x) + FMath::Abs(y * y) + FMath::Abs(z * z)
	VectorRegister PushX_0 = VectorMultiply(AbsExtentX, VectorAbs(PlanesX_0));
	VectorRegister PushY_0 = VectorMultiplyAdd(AbsExtentY, VectorAbs(PlanesY_0), PushX_0);
	VectorRegister PushOut_0 = VectorMultiplyAdd(AbsExtentZ, VectorAbs(PlanesZ_0), PushY_0);

	// Check for completely outside
	if (VectorAnyGreaterThan(Distance_0, PushOut_0))
	{
		return false;
	}

	// Calculate the distance (x * x) + (y * y) + (z * z) - w
	VectorRegister DistX_1 = VectorMultiply(OrigX, PlanesX_1);
	VectorRegister DistY_1 = VectorMultiplyAdd(OrigY, PlanesY_1, DistX_1);
	VectorRegister DistZ_1 = VectorMultiplyAdd(OrigZ, PlanesZ_1, DistY_1);
	VectorRegister Distance_1 = VectorSubtract(DistZ_1, PlanesW_1);
	// Now do the push out FMath::Abs(x * x) + FMath::Abs(y * y) + FMath::Abs(z * z)
	VectorRegister PushX_1 = VectorMultiply(AbsExtentX, VectorAbs(PlanesX_1));
	VectorRegister PushY_1 = VectorMultiplyAdd(AbsExtentY, VectorAbs(PlanesY_1), PushX_1);
	VectorRegister PushOut_1 = VectorMultiplyAdd(AbsExtentZ, VectorAbs(PlanesZ_1), PushY_1);

	// Check for completely outside
	if (VectorAnyGreaterThan(Distance_1, PushOut_1))
	{
		return false;
	}
	return true;
}

struct FFrustumCullingFlags
{
	bool bShouldVisibilityCull;
	bool bUseCustomCulling;
	bool bUseSphereTestFirst;
	bool bUseFastIntersect;
	bool bUseVisibilityOctree;
	bool bHasHiddenPrimitives;
	bool bHasShowOnlyPrimitives;
};

// Returns true if the frustum and bounds intersect
inline bool IsPrimitiveVisible(FViewInfo& View, const FPlane* PermutedPlanePtr, const FConvexVolume& ViewCullingFrustum, const FPrimitiveBounds& Bounds, int32 VisibilityId, FFrustumCullingFlags Flags)
{
	// The custom culling and sphere culling are additional tests, meaning that if they pass, the
	// remaining culling tests will still be performed.  If any of the tests fail, then the primitive
	// is culled, and the remaining tests do not need be performed

	if (Flags.bUseCustomCulling && !View.CustomVisibilityQuery->IsVisible(VisibilityId, FBoxSphereBounds(Bounds.BoxSphereBounds.Origin, Bounds.BoxSphereBounds.BoxExtent, Bounds.BoxSphereBounds.SphereRadius)))
	{
		return false;
	}

	if (Flags.bUseSphereTestFirst && !ViewCullingFrustum.IntersectSphere(Bounds.BoxSphereBounds.Origin, Bounds.BoxSphereBounds.SphereRadius))
	{
		return false;
	}

	if (Flags.bUseFastIntersect)
	{
		return IntersectBox8Plane(Bounds.BoxSphereBounds.Origin, Bounds.BoxSphereBounds.BoxExtent, PermutedPlanePtr);
	}
	else
	{
		return ViewCullingFrustum.IntersectBox(Bounds.BoxSphereBounds.Origin, Bounds.BoxSphereBounds.BoxExtent);
	}
}

inline bool IsPrimitiveHidden(const FViewInfo& View, SceneData::FPrimitiveId ScenePrimitiveId, FFrustumCullingFlags Flags)
{
	// If any primitives are explicitly hidden, remove them now.
	if (Flags.bHasHiddenPrimitives && View.HiddenPrimitivesMap[ScenePrimitiveId])
	{
		return true;
	}

	// If the view has any show only primitives, hide everything else
	if (Flags.bHasShowOnlyPrimitives && !View.ShowOnlyPrimitivesMap[ScenePrimitiveId])
	{
		return true;
	}

	return false;
}

#if RHI_RAYTRACING

inline bool ShouldCullForRayTracing(const FScene& Scene, const FRayTracingSceneExtension& RayTracingSceneExtension, FViewInfo& View, SceneData::FPrimitiveId ScenePrimitiveId, ERayTracingPrimitiveFlags PrimitiveRayTracingFlags, Experimental::FHashElementId GroupId)
{
	const FRayTracingCullingParameters& RayTracingCullingParameters = View.RayTracingCullingParameters;

	if (RayTracing::CullPrimitiveByFlags(RayTracingCullingParameters, PrimitiveRayTracingFlags))
	{
		return true;
	}

	const bool bIsFarFieldPrimitive = EnumHasAnyFlags(PrimitiveRayTracingFlags, ERayTracingPrimitiveFlags::FarField);

	if (RayTracingCullingParameters.bCullUsingGroupIds && GroupId.IsValid())
	{
		const FRayTracingSceneExtension::FRayTracingCullingGroup& CullingGroup = RayTracingSceneExtension.GetCullingGroup(GroupId);
		return RayTracing::ShouldCullBounds(RayTracingCullingParameters, CullingGroup.Bounds, CullingGroup.MinDrawDistance, bIsFarFieldPrimitive);
	}
	else
	{
		const FPrimitiveBounds& RESTRICT Bounds = Scene.PrimitiveData.PrimitiveBounds[ScenePrimitiveId];
		return RayTracing::ShouldCullBounds(RayTracingCullingParameters, Bounds.BoxSphereBounds, Bounds.MinDrawDistance, bIsFarFieldPrimitive);
	}
};
#endif //RHI_RAYTRACING

///////////////////////////////////////////////////////////////////////////////

// (brad.blankenship): This is an initial prototype of the work for having objects cull themselves by
// their projected screen size. It's very simple right now, only taking into account the r^2 vs. the cutoff. 
// as part of the future work for the prototype we are looking at enabling a fade between visible and not visible
// to reduce popin, as well as seeing what it would take to piggyback off of other features such as closeness to
// screen center, view relevance, etc.
float GMinScreenBoundsRadius = 0.0f;
static FAutoConsoleVariableRef CVarFrustumCullMinScreenBoundsRadius(
	TEXT("r.MinScreenBoundsRadius.Experimental"),
	GMinScreenBoundsRadius,
	TEXT("Specifies a minimum value for the screen space radius of the projected bounding sphere for visibility tests. ")
	TEXT("Value must be from 0.0 (disabled) to 1.0 (100% of the longest dimension of the screen). "),
	ECVF_Scalability | ECVF_RenderThreadSafe
);

float GMinScreenBoundsSphereRadiusCutoff = 1.0f;
static FAutoConsoleVariableRef CVarFrustumCullMinScreenBoundsSphereRadiusCutoff(
	TEXT("r.MinScreenBoundsSphereRadiusCutoff.Experimental"),
	GMinScreenBoundsSphereRadiusCutoff,
	TEXT("Specifies a minimum value for the minimum size of a sphere radius needed for testing objects. ")
	TEXT("This helps to account for objects with near zero bounds that have not been properly updated or ")
	TEXT("are setup to not be dependent on their bounds for rendering checks. Defaults to 1.0 (in world units)."),
	ECVF_Scalability | ECVF_RenderThreadSafe
);

float GMinScreenBoundsIgnoreDistance = 0.0f;
static FAutoConsoleVariableRef CVarFrustumCullMinScreenBoundsIgnoreDistance(
	TEXT("r.MinScreenBoundsIgnoreDistance.Experimental"),
	GMinScreenBoundsIgnoreDistance,
	TEXT("Specifies a minimum distance at which screen bounds radius testing will begin and anything less will be ignored. ")
	TEXT("Value must be from 0.0 (disabled) and upwards (in world units). "),
	ECVF_Scalability | ECVF_RenderThreadSafe
);

float GMinScreenBoundsRadiusRuntimeReflection = 0.02f;
static FAutoConsoleVariableRef CVarMinScreenBoundsRadiusRuntimeReflection(
	TEXT("r.MinScreenBoundsRadius.RuntimeReflection"),
	GMinScreenBoundsRadiusRuntimeReflection,
	TEXT("Specifies a minimum value for the screen space radius of the projected bounding sphere for visibility tests, for ambient lighting volume scene captures. ")
	TEXT("Value must be from 0.0 (disabled) to 1.0 (100% of the longest dimension of the screen). "),
	ECVF_Scalability | ECVF_RenderThreadSafe
);

///////////////////////////////////////////////////////////////////////////////

static void CullOctree(const FScene& Scene, FViewInfo& View, const FFrustumCullingFlags& Flags, FSceneBitArray& OutVisibleNodes, const FConvexVolume& ViewCullingFrustum)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(SceneVisibility_CullOctree);

	const auto PrimitiveOctree = Scene.GetExtension<FPrimitiveOctreeExtension>().Octree.GetReadView();

	// Two bits per octree node, 1st bit is Inside Frustum, 2nd bit is Outside Frustum
	OutVisibleNodes.Init(false, PrimitiveOctree->GetNumNodes() * 2);

	PrimitiveOctree->FindNodesWithPredicate(
		[&View, &OutVisibleNodes, &Flags, &ViewCullingFrustum](FPrimitiveOctree::FNodeIndex ParentNodeIndex, FPrimitiveOctree::FNodeIndex NodeIndex, const FBoxCenterAndExtent& NodeBounds)
		{
			// If the parent node is completely contained there is no need to test containment
			if (ParentNodeIndex != INDEX_NONE && !OutVisibleNodes[(ParentNodeIndex * 2) + 1])
			{
				OutVisibleNodes[NodeIndex * 2] = true;
				OutVisibleNodes[NodeIndex * 2 + 1] = false;
				return true;
			}

			const FPlane* PermutedPlanePtr = ViewCullingFrustum.PermutedPlanes.GetData();
			bool bIntersects = false;

			if (Flags.bUseFastIntersect)
			{
				bIntersects = IntersectBox8Plane(NodeBounds.Center, NodeBounds.Extent, PermutedPlanePtr);
			}
			else
			{
				bIntersects = ViewCullingFrustum.IntersectBox(NodeBounds.Center, NodeBounds.Extent);
			}

			if (bIntersects)
			{
				OutVisibleNodes[NodeIndex * 2] = true;
				OutVisibleNodes[NodeIndex * 2 + 1] = ViewCullingFrustum.GetBoxIntersectionOutcode(NodeBounds.Center, NodeBounds.Extent).GetOutside();
			}

			return bIntersects;
		},
		[](FPrimitiveOctree::FNodeIndex /*ParentNodeIndex*/, FPrimitiveOctree::FNodeIndex /*NodeIndex*/, const FBoxCenterAndExtent& /*NodeBounds*/)
		{

		});
}

template <typename DataArrayType>
FORCEINLINE static void PrefetchIdChunk(const DataArrayType& DataArray, int32 NextIdChunkIndex)
{
	if (const auto* RESTRICT ChunkData = DataArray.GetIdChunkData(NextIdChunkIndex))
	{
		FPlatformMisc::Prefetch(ChunkData);
	}
}

#if RHI_RAYTRACING
struct FRayTracingCullingHelper
{
	FRayTracingCullingHelper(const FScene& Scene, bool bRayTracingEnabled)
		: Extension(bRayTracingEnabled ? &Scene.GetExtension<FRayTracingSceneExtension>() : nullptr)
		, GroupIds(bRayTracingEnabled 
			? Extension->PrimitiveRayTracingGroupIds.GetReadView(Scene.PrimitiveData.ResolveAccessContext())
			: FScenePrimitiveData::TReadViewDirect<Experimental::FHashElementId>())
	{

	}

	const FRayTracingSceneExtension* const Extension = nullptr;
	const FScenePrimitiveData::TReadViewDirect<Experimental::FHashElementId> GroupIds;

	bool ShouldCull(const FScene& Scene, FViewInfo& View, SceneData::FPrimitiveId ScenePrimitiveId) const
	{
		return ShouldCullForRayTracing(Scene, *Extension, View, ScenePrimitiveId, Extension->PrimitiveRayTracingFlags[ScenePrimitiveId], GroupIds[ScenePrimitiveId]);
	}
};
#endif // RHI_RAYTRACING

static void UpdateAlwaysVisible(const FScene& Scene, FViewInfo& View, FFrustumCullingFlags Flags, TConstArrayView<int32> AlwaysVisibleChunks)
{
	QUICK_SCOPE_CYCLE_COUNTER(STAT_AlwaysVisible_Loop);

	constexpr int32 IdChunkSize = SceneData::FIdAllocator::ChunkSize;

	const SceneData::FChunkBitMask& AllocatedIdMask = Scene.PrimitiveData.GetAllocatedIdMask();

	uint32* RESTRICT VisWords = View.PrimitiveVisibilityMap.GetData();
#if RHI_RAYTRACING
	uint32* RESTRICT  RTWords = View.PrimitiveRayTracingVisibilityMap.GetData();

	const bool bRayTracingEnabled = IsRayTracingEnabled(View.GetShaderPlatform()) && View.IsRayTracingAllowedForView();
	const FRayTracingCullingHelper RayTracingCullingHelper(Scene, bRayTracingEnabled);
#endif

	for (int32 ChunkIndex : AlwaysVisibleChunks)
	{
		const uint64 AllocatedBits = AllocatedIdMask.GetChunkWord(ChunkIndex);
		const int32 WordBase = ChunkIndex * 2;

		VisWords[WordBase] = uint32(AllocatedBits);
		VisWords[WordBase + 1] = uint32(AllocatedBits >> 32);

	#if RHI_RAYTRACING
		if (bRayTracingEnabled && AllocatedBits != 0ULL)
		{
			const int32 ChunkStartBit = ChunkIndex * IdChunkSize;
			uint64 RayTracingBits = 0;

			for (int32 IndexInChunk = 0; IndexInChunk < IdChunkSize; ++IndexInChunk)
			{
				const uint64 Mask = 1ULL << IndexInChunk;
				if (!(AllocatedBits & Mask))
				{
					continue;
				}

				const SceneData::FPrimitiveId ScenePrimitiveId { ChunkStartBit + IndexInChunk };
				if (!IsPrimitiveHidden(View, ScenePrimitiveId, Flags))
				{
					if (!RayTracingCullingHelper.ShouldCull(Scene, View, ScenePrimitiveId))
					{
						RayTracingBits |= Mask;
					}
				}
			}

			if (RayTracingBits)
			{
				RTWords[WordBase] = uint32(RayTracingBits);
				RTWords[WordBase + 1] = uint32(RayTracingBits >> 32);
			}
		}
	#endif
	}
}

float ScreenVisibilityGetMinScreenBoundsRadiusSquared(const FSceneView& View)
{
	// Values above 1 are considered invalid, and disable size culling
	const float MinRadiusToUse = View.IsRuntimeReflectionCapture() ? GMinScreenBoundsRadiusRuntimeReflection : GMinScreenBoundsRadius;
	float MinScreenBoundsRadiusSquared = FMath::Square(MinRadiusToUse);
	if (MinScreenBoundsRadiusSquared > 1.0f)
	{
		MinScreenBoundsRadiusSquared = 0.0f;
	}

	return MinScreenBoundsRadiusSquared;
}

bool IsScreenSizeCullingElligible(FViewInfo& View, const FBoxSphereBounds& Bounds, const float MinScreenBoundsRadiusSquared)
{
	// Never cull if we do not specify the value
	if (MinScreenBoundsRadiusSquared <= 0.0f)
	{
		return false;
	}

	// Never cull objects whose sphere radius is not properly set or too small
	if (Bounds.SphereRadius < GMinScreenBoundsSphereRadiusCutoff)
	{
		return false;
	}

	// Never cull if we are close enough to the object to be culled
	if (GMinScreenBoundsIgnoreDistance > 0.0f &&
		((Bounds.Origin - View.CullingOrigin).Length() - Bounds.SphereRadius) < GMinScreenBoundsIgnoreDistance)
	{
		return false;
	}

	return true;
}

static int32 FrustumCull(const FScene& Scene, FViewInfo& View, FFrustumCullingFlags Flags, float MaxDrawDistanceScale, const FHLODVisibilityState* const HLODState, const FSceneBitArray* VisibleNodes, TConstArrayView<int32> TestedChunks)
{
	QUICK_SCOPE_CYCLE_COUNTER(STAT_FrustumCull_Loop);

	bool bDisableLODFade = GDisableLODFade || View.bDisableDistanceBasedFadeTransitions;
	const FPlane* PermutedPlanePtr = View.GetCullingFrustum().PermutedPlanes.GetData();
	const FConvexVolume& ViewCullingFrustum = View.GetCullingFrustum();
	FVector ViewOriginForDistanceCulling = View.CullingOrigin;
	float FadeRadius = bDisableLODFade ? 0.0f : GDistanceFadeMaxTravel;
	uint8 CustomVisibilityFlags = EOcclusionFlags::CanBeOccluded | EOcclusionFlags::HasPrecomputedVisibility;

	uint32 NumPrimitivesCulledForTask = 0;

	uint32* RESTRICT VisWords = View.PrimitiveVisibilityMap.GetData();
	uint32* RESTRICT FadeWords = View.PotentiallyFadingPrimitiveMap.GetData();
#if RHI_RAYTRACING
	uint32* RESTRICT  RTWords = View.PrimitiveRayTracingVisibilityMap.GetData();

	const bool bRayTracingEnabled = IsRayTracingEnabled(View.GetShaderPlatform()) && View.IsRayTracingAllowedForView();
	const FRayTracingCullingHelper RayTracingCullingHelper(Scene, bRayTracingEnabled);
#endif

	const float MinScreenBoundsRadiusSquared = ScreenVisibilityGetMinScreenBoundsRadiusSquared(View);

	// One uint64 word per 64-id allocator chunk - bit set iff the slot holds a live primitive.
	const SceneData::FChunkBitMask& AllocatedIdMask = Scene.PrimitiveData.GetAllocatedIdMask();

	const FPrimitiveOctreeExtension* OctreeExtension = Flags.bUseVisibilityOctree ? &Scene.GetExtension<FPrimitiveOctreeExtension>() : nullptr;

	constexpr int32 IdChunkSize = SceneData::FIdAllocator::ChunkSize;
	static_assert(IdChunkSize == 2 * NumBitsPerDWORD, "Frustum culling assumes an id chunk covers exactly two visibility map words");

	for (int32 SliceIndex = 0; SliceIndex < TestedChunks.Num(); ++SliceIndex)
	{
		const int32 ChunkIndex = TestedChunks[SliceIndex];
		const int32 ChunkStartBit = ChunkIndex * IdChunkSize;
		constexpr int32 NumValidBits = IdChunkSize;

		const uint64 AllocatedBits = AllocatedIdMask.GetChunkWord(ChunkIndex);

		if (AllocatedBits == 0ULL)
		{
			// Chunk holds no live primitives. Account for holes so NumVisiblePrimitives calc is correct.
			//	See: NumVisiblePrimitives = PrimitiveRange.GetMaxNumPrimitives() - NumCulledPrimitives;
			NumPrimitivesCulledForTask += NumValidBits;
			if (!Flags.bShouldVisibilityCull)
			{
				// The map is pre-initialized to all-visible in this mode; clear the hole words.
				const int32 WordBase = ChunkIndex * 2;
				VisWords[WordBase] = 0u;
				VisWords[WordBase + 1] = 0u;
			}
			continue;
		}

		// Hoist per-chunk data pointers outside the bit loop - one lookup per 64 elements.
		const FPrimitiveBounds* RESTRICT BoundsChunk = Scene.PrimitiveData.PrimitiveBounds.GetIdChunkData(ChunkIndex);
		FPrimitiveSceneProxy* const* RESTRICT ProxiesChunk = Scene.PrimitiveData.PrimitiveSceneProxies.GetIdChunkData(ChunkIndex);
		const uint8* RESTRICT OcclusionFlagsChunk = Scene.PrimitiveData.OcclusionFlags.GetIdChunkData(ChunkIndex);
		const FOctreeElementId2* RESTRICT OctreeElementIdsChunk = Flags.bUseVisibilityOctree ? OctreeExtension->ElementIds.GetIdChunkData(ChunkIndex) : nullptr;

		if (SliceIndex + 1 < TestedChunks.Num())
		{
			const int32 NextChunkIndex = TestedChunks[SliceIndex + 1];
			PrefetchIdChunk(Scene.PrimitiveData.PrimitiveBounds, NextChunkIndex);
			PrefetchIdChunk(Scene.PrimitiveData.PrimitiveSceneProxies, NextChunkIndex);
			PrefetchIdChunk(Scene.PrimitiveData.OcclusionFlags, NextChunkIndex);
		}

		uint64 VisBits = 0;
		uint64 FadingBits = 0;
	#if RHI_RAYTRACING
		uint64 RayTracingBits = 0;
	#endif

		for (int32 IndexInChunk = 0; IndexInChunk < NumValidBits; ++IndexInChunk)
		{
			const uint64 Mask = 1ULL << IndexInChunk;
			if (!(AllocatedBits & Mask))
			{
				continue;
			}

			const SceneData::FPrimitiveId ScenePrimitiveId { ChunkStartBit + IndexInChunk };

			// TODO: reformulate as mask operations outside the inner loop
			bool bPrimitiveIsHidden = IsPrimitiveHidden(View, ScenePrimitiveId, Flags);
			bool bIsVisible = !bPrimitiveIsHidden;

		#if RHI_RAYTRACING
			bool bIsVisibleInRayTracing = false;

			if (!bPrimitiveIsHidden && bRayTracingEnabled)
			{
				bIsVisibleInRayTracing = !RayTracingCullingHelper.ShouldCull(Scene, View, ScenePrimitiveId);
			}
		#endif

			const FPrimitiveBounds& RESTRICT Bounds = BoundsChunk[IndexInChunk];

			// TODO: update persistent scene visibility state from bounds dirty, change this to bit ops outside loop
			// Zero sized bounds indicates that we are not visible.
			bIsVisible &= Bounds.BoxSphereBounds.SphereRadius > 0;

			if (Flags.bShouldVisibilityCull && bIsVisible)
			{
				bool bShouldDistanceCull = true;
				bool bPartiallyOutside = true;
				bool bShouldFrustumCull = true;

				// Fading HLODs and their children must be visible, objects hidden by HLODs can be culled
				if (HLODState)
				{
					if (HLODState->IsNodeForcedVisible(ScenePrimitiveId))
					{
						bShouldDistanceCull = false;
					}
					else if (HLODState->IsNodeForcedHidden(ScenePrimitiveId))
					{
						bIsVisible = false;
					}
				}

				// Frustum first
				bShouldFrustumCull = bShouldFrustumCull && bIsVisible;
				if (bShouldFrustumCull)
				{
					if (Flags.bUseVisibilityOctree)
					{
						// If the parent octree node was completely contained by the frustum, there is no need do an additional frustum test on the primitive bounds
						// If the parent octree node is partially in the frustum, perform an additional test on the primitive bounds
						// Primitives without an octree element (e.g. Nanite when skipped) fall through to the per-primitive test.
						const FOctreeElementId2 OctreeElementId = OctreeElementIdsChunk[IndexInChunk];
						if (OctreeElementId.IsValidId())
						{
							const uint32 OctreeNodeIndex = OctreeElementId.GetNodeIndex();
						bIsVisible = (*VisibleNodes)[OctreeNodeIndex * 2];
						bPartiallyOutside = (*VisibleNodes)[OctreeNodeIndex * 2 + 1];
					}
					}

					if (bIsVisible)
					{
						int32 VisibilityId = INDEX_NONE;

						if (Flags.bUseCustomCulling &&
							((OcclusionFlagsChunk[IndexInChunk] & CustomVisibilityFlags) == CustomVisibilityFlags))
						{
							VisibilityId = ProxiesChunk[IndexInChunk]->GetVisibilityId();
						}

						bIsVisible = !bPartiallyOutside || IsPrimitiveVisible(View, PermutedPlanePtr, ViewCullingFrustum, Bounds, VisibilityId, Flags);
					}
				}

				// Screen size culling next
				if (bIsVisible && IsScreenSizeCullingElligible(View, Bounds.BoxSphereBounds, MinScreenBoundsRadiusSquared))
				{
					bIsVisible = !IsScreenSizeCulled(View, Bounds.BoxSphereBounds, MinScreenBoundsRadiusSquared);
				}

				// Distance cull if frustum cull passed
				bShouldDistanceCull = bShouldDistanceCull && bIsVisible;
				if (bShouldDistanceCull)
				{
					// If cull distance is disabled, always show the primitive (except foliage)
					if (View.Family->EngineShowFlags.As<FPrimitiveShowFlags>().DistanceCulledPrimitives
						&& !ProxiesChunk[IndexInChunk]->IsDetailMesh()) // Proxy call is intentionally behind the DistancedCulledPrimitives check to prevent an expensive memory read
					{
						bShouldDistanceCull = false;
					}
				}

				if (bShouldDistanceCull)
				{
					// Preserve infinite draw distance
					bool bHasMaxDrawDistance = Bounds.MaxCullDistance < FLT_MAX;
					bool bHasMinDrawDistance = Bounds.MinDrawDistance > 0;

					if (bHasMaxDrawDistance || bHasMinDrawDistance)
					{
						float MaxDrawDistance = Bounds.MaxCullDistance * MaxDrawDistanceScale;
						float MinDrawDistanceSq = FMath::Square(Bounds.MinDrawDistance * MaxDrawDistanceScale);
						float ClosestDistSquared, FurthestDistSquared;

						if (GDistanceCullToSphereEdge)
						{
							ComputeDistances(Bounds, ViewOriginForDistanceCulling, ClosestDistSquared, FurthestDistSquared);
						}
						else
						{
							ClosestDistSquared = FurthestDistSquared = FVector::DistSquared(Bounds.BoxSphereBounds.Origin, ViewOriginForDistanceCulling);
						}

						// Always test the fade in distance.  If a primitive was set to always draw, it may need to be faded in.
						if (bHasMaxDrawDistance)
						{
							float MaxFadeDistanceSquared = FMath::Square(MaxDrawDistance + FadeRadius);
							float MinFadeDistanceSquared = FMath::Square(MaxDrawDistance - FadeRadius);
							if ((ClosestDistSquared < MaxFadeDistanceSquared && ClosestDistSquared > MinFadeDistanceSquared)
								&& ProxiesChunk[IndexInChunk]->IsUsingDistanceCullFade())  // Proxy call is intentionally behind the fade check to prevent an expensive memory read
							{
								FadingBits |= Mask;
							}
						}

						// Check for distance culling first
						const bool bFarDistanceCulled = bHasMaxDrawDistance && (ClosestDistSquared > FMath::Square(MaxDrawDistance));
						const bool bNearDistanceCulled = bHasMinDrawDistance && (FurthestDistSquared < MinDrawDistanceSq);

						bool bIsDistanceCulled = bNearDistanceCulled || bFarDistanceCulled;

						if (bIsDistanceCulled)
						{
							bIsVisible = false;
						}

					#if RHI_RAYTRACING
						if (bFarDistanceCulled)
						{
							bIsVisibleInRayTracing = false;
						}
					#endif
					}
				}
			}

			if (bIsVisible)
			{
				// The primitive is visible!
				VisBits |= Mask;
			}

		#if RHI_RAYTRACING
			if (bIsVisibleInRayTracing)
			{
				RayTracingBits |= Mask;
			}
		#endif
		}

		// Each id chunk covers two consecutive 32-bit words of the view bit arrays; split the 64-bit results.
		const int32 WordBase = ChunkIndex * 2;

		if (!Flags.bShouldVisibilityCull)
		{
			// Visibility culling disabled: keep the pre-populated visibility state (all-visible, or the frozen
			// set), masked to live primitives so id holes never appear visible. 
			const uint64 ExistingBits = uint64(VisWords[WordBase]) | (uint64(VisWords[WordBase + 1]) << 32);
			VisBits = ExistingBits & AllocatedBits;
		}

		// Count everything not published as visible (including id holes) such that NumVisiblePrimitives calc is correct.
		//	See: NumVisiblePrimitives = PrimitiveRange.GetMaxNumPrimitives() - NumCulledPrimitives;
		NumPrimitivesCulledForTask += NumValidBits - int32(FMath::CountBits64(VisBits));

		if (Flags.bShouldVisibilityCull && FadingBits)
		{
			FadeWords[WordBase] = uint32(FadingBits);
			FadeWords[WordBase + 1] = uint32(FadingBits >> 32);
		}

		VisWords[WordBase] = uint32(VisBits);
		VisWords[WordBase + 1] = uint32(VisBits >> 32);

	#if RHI_RAYTRACING
		if (RayTracingBits)
		{
			RTWords[WordBase] = uint32(RayTracingBits);
			RTWords[WordBase + 1] = uint32(RayTracingBits >> 32);
		}
	#endif
	}

	return NumPrimitivesCulledForTask;
}

///////////////////////////////////////////////////////////////////////////////

static void ClearStalePrimitiveFadingStates(FViewInfo& View, FSceneViewState* ViewState)
{
	if (!ViewState)
	{
		return;
	}

	const uint32 PrevFrameNumber = ViewState->PrevFrameNumber;
	const float CurrentRealTime = View.Family->Time.GetRealTimeSeconds();

	// First clear any stale fading states.
	for (FPrimitiveFadingStateMap::TIterator It(ViewState->PrimitiveFadingStates); It; ++It)
	{
		FPrimitiveFadingState& FadingState = It.Value();
		if (FadingState.FrameNumber != PrevFrameNumber ||
			(IsValidRef(FadingState.UniformBuffer) && CurrentRealTime >= FadingState.EndTime))
		{
			It.RemoveCurrent();
		}
	}
}

static void UpdatePrimitiveFadingStateHelper(FPrimitiveFadingState& FadingState, const FViewInfo& View, bool bVisible)
{
	if (FadingState.bValid)
	{
		if (FadingState.bIsVisible != bVisible)
		{
			float CurrentRealTime = View.Family->Time.GetRealTimeSeconds();

			// Need to kick off a fade, so make sure that we have fading state for that
			if (!IsValidRef(FadingState.UniformBuffer))
			{
				// Primitive is not currently fading.  Start a new fade!
				FadingState.EndTime = CurrentRealTime + GFadeTime;

				if (bVisible)
				{
					// Fading in
					// (Time - StartTime) / FadeTime
					FadingState.FadeTimeScaleBias.X = 1.0f / GFadeTime;
					FadingState.FadeTimeScaleBias.Y = -CurrentRealTime / GFadeTime;
				}
				else
				{
					// Fading out
					// 1 - (Time - StartTime) / FadeTime
					FadingState.FadeTimeScaleBias.X = -1.0f / GFadeTime;
					FadingState.FadeTimeScaleBias.Y = 1.0f + CurrentRealTime / GFadeTime;
				}

				FDistanceCullFadeUniformShaderParameters Uniforms;
				Uniforms.FadeTimeScaleBias = FVector2f(FadingState.FadeTimeScaleBias);	// LWC_TODO: Precision loss
				FadingState.UniformBuffer = FDistanceCullFadeUniformBufferRef::CreateUniformBufferImmediate(Uniforms, UniformBuffer_MultiFrame);
			}
			else
			{
				// Reverse fading direction but maintain current opacity
				// Solve for d: a*x+b = -a*x+d
				FadingState.FadeTimeScaleBias.Y = 2.0f * CurrentRealTime * FadingState.FadeTimeScaleBias.X + FadingState.FadeTimeScaleBias.Y;
				FadingState.FadeTimeScaleBias.X = -FadingState.FadeTimeScaleBias.X;

				if (bVisible)
				{
					// Fading in
					// Solve for x: a*x+b = 1
					FadingState.EndTime = (1.0f - FadingState.FadeTimeScaleBias.Y) / FadingState.FadeTimeScaleBias.X;
				}
				else
				{
					// Fading out
					// Solve for x: a*x+b = 0
					FadingState.EndTime = -FadingState.FadeTimeScaleBias.Y / FadingState.FadeTimeScaleBias.X;
				}

				FDistanceCullFadeUniformShaderParameters Uniforms;
				Uniforms.FadeTimeScaleBias = FVector2f(FadingState.FadeTimeScaleBias);	// LWC_TODO: Precision loss
				FadingState.UniformBuffer = FDistanceCullFadeUniformBufferRef::CreateUniformBufferImmediate(Uniforms, UniformBuffer_MultiFrame);
			}
		}
	}

	FadingState.FrameNumber = View.Family->FrameNumber;
	FadingState.bIsVisible = bVisible;
	FadingState.bValid = true;
}

static void UpdatePrimitiveFading(const FScene& Scene, FViewInfo& View, FSceneViewState* ViewState, FPrimitiveRange PrimitiveRange)
{
	if (!ViewState)
	{
		return;
	}

	SCOPE_CYCLE_COUNTER(STAT_UpdatePrimitiveFading);

	// Should we allow fading transitions at all this frame?  For frames where the camera moved
	// a large distance or where we haven't rendered a view in awhile, it's best to disable
	// fading so users don't see unexpected object transitions.
	if (!GDisableLODFade && !View.bDisableDistanceBasedFadeTransitions)
	{
		// Do a pass over potentially fading primitives and update their states.
		const auto PrimitiveComponentIds = Scene.PrimitiveData.PrimitiveComponentIds.GetReadView();

#if RHI_RAYTRACING
		const bool bRayTracingEnabled = IsRayTracingEnabled(View.GetShaderPlatform()) && View.IsRayTracingAllowedForView();
		FRayTracingCullingHelper RayTracingCullingHelper(Scene, bRayTracingEnabled);
#endif

		ForEachSetBitInChunks(View.PotentiallyFadingPrimitiveMap, PrimitiveRange.Chunks, [&](const FSceneRendererPrimitiveBitArray::FIterator& BitIt)
		{
			const SceneData::FPrimitiveId ScenePrimitiveId = BitIt.GetIndex();
			bool bVisible = View.PrimitiveVisibilityMap.AccessCorrespondingBit(BitIt);
			FPrimitiveFadingState& FadingState = ViewState->PrimitiveFadingStates.FindOrAdd(PrimitiveComponentIds[ScenePrimitiveId]);
			UpdatePrimitiveFadingStateHelper(FadingState, View, bVisible);
			FRHIUniformBuffer* UniformBuffer = FadingState.UniformBuffer;
			if (UniformBuffer && !bVisible)
			{
				// If the primitive is fading out make sure it remains visible.
				View.PrimitiveVisibilityMap.AccessCorrespondingBit(BitIt) = true;

			#if RHI_RAYTRACING
				if (bRayTracingEnabled)
				{
					// Cannot just assume the ray tracing visibility will be true, so a complete recalculation for its culling needs to happen
					// This should be a very rare occurrence, so the hit is not worrisome.
					// TODO:  Could this be moved into the actual culling phase?
					if (!RayTracingCullingHelper.ShouldCull(Scene, View, ScenePrimitiveId))
					{
						View.PrimitiveRayTracingVisibilityMap.AccessCorrespondingBit(BitIt) = true;
					}
				}
			#endif
			}
			View.PrimitiveFadeUniformBuffers[ScenePrimitiveId] = UniformBuffer;
			View.PrimitiveFadeUniformBufferMap[ScenePrimitiveId] = UniformBuffer != nullptr;
		});
	}
}

bool FViewInfo::UpdatePrimitiveFadingState(const FPrimitiveSceneInfo* PrimitiveSceneInfo, bool bFadingIn)
{
	// Update distance-based visibility and fading state if it has not already been updated.
	const SceneData::FPrimitiveId ScenePrimitiveId = PrimitiveSceneInfo->GetSceneDataId();
	const FRelativeBitReference PrimitiveBit(ScenePrimitiveId.Index);
	bool bStillFading = false;

	if (!PotentiallyFadingPrimitiveMap.AccessCorrespondingBit(PrimitiveBit))
	{
		FPrimitiveFadingState& FadingState = ViewState->PrimitiveFadingStates.FindOrAdd(PrimitiveSceneInfo->PrimitiveComponentId);
		UpdatePrimitiveFadingStateHelper(FadingState, *this, bFadingIn);
		FRHIUniformBuffer* UniformBuffer = FadingState.UniformBuffer;
		bStillFading = UniformBuffer != nullptr;
		PrimitiveFadeUniformBuffers[ScenePrimitiveId] = UniformBuffer;
		PrimitiveFadeUniformBufferMap[ScenePrimitiveId] = UniformBuffer != nullptr;
		PotentiallyFadingPrimitiveMap.AccessCorrespondingBit(PrimitiveBit) = true;
	}

	// If we're still fading then make sure the object is still drawn, even if it's beyond the max draw distance
	return !bFadingIn && !bStillFading;
}

///////////////////////////////////////////////////////////////////////////////

FFilterStaticMeshesForViewData::FFilterStaticMeshesForViewData(FViewInfo& View)
{
	ViewOrigin = View.ViewMatrices.GetViewOrigin();

	// outside of the loop to be more efficient
	ForcedLODLevel = (View.Family->EngineShowFlags.As<FPrimitiveShowFlags>().LOD) ? GetCVarForceLOD() : 0;

	LODScale = CVarStaticMeshLODDistanceScale.GetValueOnRenderThread() * View.LODDistanceFactor;

	MinScreenRadiusForDepthPrepassSquared = GMinScreenRadiusForDepthPrepass * GMinScreenRadiusForDepthPrepass;

	bFullEarlyZPass = ShouldForceFullDepthPass(View.GetShaderPlatform());
}

///////////////////////////////////////////////////////////////////////////////

FDrawCommandRelevancePacket::FDrawCommandRelevancePacket()
{
	bUseCachedMeshDrawCommands = UseCachedMeshDrawCommands();

	for (int32 PassIndex = 0; PassIndex < EMeshPass::Num; ++PassIndex)
	{
		NumDynamicBuildRequestElements[PassIndex] = 0;
	}
}

void FDrawCommandRelevancePacket::AddCommandsForMesh(const FAddCommandsForMeshContext& Context, EMeshPass::Type PassType)
{
	if (Context.bSkipNaniteMesh)
	{
		return;
	}

	const bool bUseCachedMeshCommand = bUseCachedMeshDrawCommands
		&& !!(FPassProcessorManager::GetPassFlags(Context.ShadingPath, PassType) & EMeshPassFlags::CachedMeshCommands)
		&& Context.StaticMeshRelevance.bSupportsCachingMeshDrawCommands
		&& Context.bCanCache;

	if (bUseCachedMeshCommand)
	{
		const int32 StaticMeshCommandInfoIndex = Context.CommandInfosEntry.GetCommandInfoIndex(Context.MeshIndex, PassType);
		if (StaticMeshCommandInfoIndex >= 0)
		{
			const FCachedMeshDrawCommandInfo& CachedMeshDrawCommand = Context.CommandInfosEntry.CommandInfos[StaticMeshCommandInfoIndex];

			// AddUninitialized_GetRef()
			VisibleCachedDrawCommands[(uint32)PassType].AddUninitialized();
			FVisibleMeshDrawCommand& NewVisibleMeshDrawCommand = VisibleCachedDrawCommands[(uint32)PassType].Last();
			const FMeshDrawCommand& MeshDrawCommand = Context.StaticMeshExtension.GetStateBuckets(PassType).GetByElementId(CachedMeshDrawCommand.StateBucketId).Key;

			NewVisibleMeshDrawCommand.Setup(
				&MeshDrawCommand,
				Context.PrimitiveIdInfo,
				CachedMeshDrawCommand.StateBucketId,
				CachedMeshDrawCommand.MeshFillMode,
				CachedMeshDrawCommand.MeshCullMode,
				CachedMeshDrawCommand.Flags,
				CachedMeshDrawCommand.SortKey,
				CachedMeshDrawCommand.CullingPayload,
				Context.CullingPayloadFlags);
		}
	}
	else
	{
		NumDynamicBuildRequestElements[PassType] += Context.StaticMeshRelevance.NumElements;
		DynamicBuildRequests[PassType].Add(&Context.StaticMesh);
		DynamicBuildFlags[PassType].Add(Context.CullingPayloadFlags);
	}
}

///////////////////////////////////////////////////////////////////////////////

FRelevancePacket::FRelevancePacket(
	FVisibilityTaskData& InTaskData,
	const FViewInfo& InView,
	int32 InViewIndex,
	const FFilterStaticMeshesForViewData& InViewData,
	FSceneCullingRendererHierarchicalCullingQuery* InSceneCullingQuery,
	uint8* InMarkMasks,
	const UE::Tasks::FTask& InPrerequisitesTask)
	: CurrentWorldTime(InView.Family->Time.GetWorldTimeSeconds())
	, DeltaWorldTime(InView.Family->Time.GetDeltaWorldTimeSeconds())
	, TaskData(InTaskData)
	, TaskConfig(InTaskData.TaskConfig)
	, Scene(TaskData.Scene)
	, View(InView)
	, ViewCommands(TaskData.DynamicMeshElements.ViewCommandsPerView[InViewIndex])
	, ViewBit(1 << InViewIndex)
	, ViewData(InViewData)
	, DynamicPrimitiveViewMasks(TaskData.DynamicMeshElements.PrimitiveViewMasks)
	, SceneCullingQuery(InSceneCullingQuery)
	, MarkMasks(InMarkMasks)
	, PrerequisitesTask(InPrerequisitesTask)
	, Input(TaskConfig.Relevance.NumPrimitivesPerPacket)
	, NotDrawRelevant(TaskConfig.Relevance.NumPrimitivesPerPacket)
	, TranslucentSelfShadowPrimitives(TaskConfig.Relevance.NumPrimitivesPerPacket)
	, VisibleDynamicPrimitivesWithSimpleLights(TaskConfig.Relevance.NumPrimitivesPerPacket)
	, DirtyIndirectLightingCacheBufferPrimitives(TaskConfig.Relevance.NumPrimitivesPerPacket)
	, NaniteCustomDepthInstances(TaskConfig.Relevance.NumPrimitivesPerPacket)
	, PrimitivesLODMask(TaskConfig.Relevance.NumPrimitivesPerPacket)
	, bAddLightmapDensityCommands(TaskData.bAddLightmapDensityCommands)
	, bAddDebugViewModeCommands(TaskData.bAddDebugViewModeCommands)
{}

void FRelevancePacket::LaunchComputeRelevanceTask()
{
	check(!bComputeRelevanceTaskLaunched);

	if (!Input.IsEmpty())
	{
		bComputeRelevanceTaskLaunched = true;

		if (TaskData.DynamicMeshElements.CommandPipe)
		{
			TaskData.DynamicMeshElements.CommandPipe->AddNumCommands(1);
		}

		ComputeRelevanceTask = UE::Tasks::Launch(UE_SOURCE_LOCATION, [this]
		{
			FTaskTagScope Scope(ETaskTag::EParallelRenderingThread);
			SceneData::FTaskAccessScope AccessScope(TaskData.Tasks.RelevanceAccess);
			FDynamicPrimitiveIndexList DynamicPrimitiveIndexList;
			ComputeRelevance(DynamicPrimitiveIndexList);

			if (TaskData.DynamicMeshElements.CommandPipe)
			{
				if (DynamicPrimitiveIndexList.IsEmpty())
				{
					TaskData.DynamicMeshElements.CommandPipe->ReleaseNumCommands(1);
				}
				else
				{
					TaskData.DynamicMeshElements.CommandPipe->EnqueueCommand(MoveTemp(DynamicPrimitiveIndexList));
				}
			}

		}, MakeArrayView<UE::Tasks::FTask>({ PrerequisitesTask, TaskData.Tasks.RelevanceAccessPrerequisites }), TaskConfig.Relevance.ComputeRelevanceTaskPriority);
	}
}

void FRelevancePacket::Finalize()
{
	FViewInfo& WriteView = const_cast<FViewInfo&>(View);
	FViewCommands& WriteViewCommands = const_cast<FViewCommands&>(ViewCommands);
	const EShadingPath ShadingPath = GetFeatureLevelShadingPath(Scene.GetFeatureLevel());

	for (SceneData::FPrimitiveId ScenePrimitiveId : NotDrawRelevant.Prims)
	{
		WriteView.PrimitiveVisibilityMap[ScenePrimitiveId] = false;
	}

	TaskConfig.Relevance.NumPrimitivesProcessed += Input.Prims.Num();

	WriteView.ShadingModelMaskInView |= CombinedShadingModelMask;
	WriteView.bUsesGlobalDistanceField |= bUsesGlobalDistanceField;
	WriteView.bUsesLightingChannels |= bUsesLightingChannels;
	WriteView.bTranslucentSurfaceLighting |= bTranslucentSurfaceLighting;
	WriteView.bSceneHasSkyMaterial |= bSceneHasSkyMaterial;
	WriteView.bHasSingleLayerWaterMaterial |= bHasSingleLayerWaterMaterial;
	WriteView.bUsesSecondStageDepthPass |= bUsesSecondStageDepthPass && ShadingPath != EShadingPath::Mobile;
	VisibleDynamicPrimitivesWithSimpleLights.AppendTo(WriteView.VisibleDynamicPrimitivesWithSimpleLights);
	WriteView.NumVisibleDynamicPrimitives += NumVisibleDynamicPrimitives;
	WriteView.NumVisibleDynamicEditorPrimitives += NumVisibleDynamicEditorPrimitives;
	WriteView.TranslucentPrimCount.Append(TranslucentPrimCount);
	WriteView.bHasDistortionPrimitives |= bHasDistortionPrimitives;
	WriteView.bHasCustomDepthPrimitives |= bHasCustomDepthPrimitives;
	WriteView.CustomDepthStencilValues.Append(CustomDepthStencilValues);
	NaniteCustomDepthInstances.AppendTo(WriteView.NaniteCustomDepthInstances);
	WriteView.bUsesCustomDepth |= bUsesCustomDepth;
	WriteView.bUsesMotionVectorWorldOffset |= bUsesMotionVectorWorldOffset;
	WriteView.bSLWUsesMotionVectorWorldOffset |= bSLWUsesMotionVectorWorldOffset;
	WriteView.bUsesCustomStencil |= bUsesCustomStencil;
	WriteView.SubstrateViewData.MaxClosurePerPixel = FMath::Max(WriteView.SubstrateViewData.MaxClosurePerPixel, 8u - FMath::CountLeadingZeros8(SubstrateClosureCountMask));
	WriteView.SubstrateViewData.MaxBytesPerPixel = FMath::Max(WriteView.SubstrateViewData.MaxBytesPerPixel, SubstrateUintPerPixel * 4u);
	WriteView.SubstrateViewData.UsesTileTypeMask |= SubstrateTileTypeMask;
	WriteView.SubstrateViewData.bUsesAnisotropy |= bUsesAnisotropy;
	DirtyIndirectLightingCacheBufferPrimitives.AppendTo(WriteView.DirtyIndirectLightingCacheBufferPrimitives);

	WriteView.VolumetricMeshBatches.Append(VolumetricMeshBatches);
	WriteView.HeterogeneousVolumesMeshBatches.Append(HeterogeneousVolumesMeshBatches);
	WriteView.SkyMeshBatches.Append(SkyMeshBatches);
	WriteView.SortedTrianglesMeshBatches.Append(SortedTrianglesMeshBatches);
	WriteView.AVBOIT.OptOutMeshBatches.Append(AVBOITOptOutMeshBatches);
	WriteView.AVBOIT.bHasDepthWeightedMeshes |= bAVBOITHasDepthWeightedMeshes;

	for (FPrimitiveLODMask PrimitiveLODMask : PrimitivesLODMask.Prims)
	{
		WriteView.PrimitivesLODMask[PrimitiveLODMask.PrimitiveIndex] = PrimitiveLODMask.LODMask;
	}

	for (int32 PassIndex = 0; PassIndex < EMeshPass::Num; PassIndex++)
	{
		if (PassIndex == EMeshPass::NaniteMeshPass && Scene.ShouldSkipAlwaysVisible())
		{
			continue;
		}

		FPassDrawCommandArray& SrcCommands = DrawCommandPacket.VisibleCachedDrawCommands[PassIndex];
		FMeshCommandOneFrameArray& DstCommands = WriteViewCommands.MeshCommands[PassIndex];
		if (SrcCommands.Num() > 0)
		{
			static_assert(sizeof(SrcCommands[0]) == sizeof(DstCommands[0]), "Memcpy sizes must match.");
			const int32 PrevNum = DstCommands.AddUninitialized(SrcCommands.Num());
			FMemory::Memcpy(&DstCommands[PrevNum], &SrcCommands[0], SrcCommands.Num() * sizeof(SrcCommands[0]));
		}

		FPassDrawCommandBuildRequestArray& SrcRequests = DrawCommandPacket.DynamicBuildRequests[PassIndex];
		TArray<const FStaticMeshBatch*, SceneRenderingAllocator>& DstRequests = WriteViewCommands.DynamicMeshCommandBuildRequests[PassIndex];
		if (SrcRequests.Num() > 0)
		{
			static_assert(sizeof(SrcRequests[0]) == sizeof(DstRequests[0]), "Memcpy sizes must match.");
			const int32 PrevNum = DstRequests.AddUninitialized(SrcRequests.Num());
			FMemory::Memcpy(&DstRequests[PrevNum], &SrcRequests[0], SrcRequests.Num() * sizeof(SrcRequests[0]));
		}

		FPassDrawCommandBuildFlagsArray& SrcFlags = DrawCommandPacket.DynamicBuildFlags[PassIndex];
		TArray<EMeshDrawCommandCullingPayloadFlags, SceneRenderingAllocator>& DstFlags = WriteViewCommands.DynamicMeshCommandBuildFlags[PassIndex];
		if (SrcFlags.Num() > 0)
		{
			static_assert(sizeof(SrcFlags[0]) == sizeof(DstFlags[0]), "Memcpy sizes must match.");
			const int32 PrevNum = DstFlags.AddUninitialized(SrcFlags.Num());
			FMemory::Memcpy(&DstFlags[PrevNum], &SrcFlags[0], SrcFlags.Num() * sizeof(SrcFlags[0]));
		}

		WriteViewCommands.NumDynamicMeshCommandBuildRequestElements[PassIndex] += DrawCommandPacket.NumDynamicBuildRequestElements[PassIndex];
	}

	// Prepare translucent self shadow uniform buffers.
	for (SceneData::FPrimitiveId ScenePrimitiveId : TranslucentSelfShadowPrimitives.Prims)
	{
		FUniformBufferRHIRef& UniformBuffer = WriteView.TranslucentSelfShadowUniformBufferMap.FindOrAdd(ScenePrimitiveId);

		if (!UniformBuffer)
		{
			FTranslucentSelfShadowUniformParameters Parameters;
			SetupTranslucentSelfShadowUniformParameters(nullptr, Parameters);
			UniformBuffer = FTranslucentSelfShadowUniformParameters::CreateUniformBuffer(Parameters, EUniformBufferUsage::UniformBuffer_SingleFrame);
		}
	}
}

FLODMask ComputePrimitiveMeshLODs(const FViewInfo& View, int32 ViewForcedLODLevel, float ViewLODScale, const FStaticMeshSceneExtension::FStaticMeshes& StaticMeshesEntry, const FPrimitiveSceneProxy* PrimitiveSceneProxy, const FPrimitiveSceneInfo* PrimitiveSceneInfo, SceneData::FPrimitiveId ScenePrimitiveId, const FBoxSphereBounds& Bounds, FSceneCullingRendererHierarchicalCullingQuery* SceneCullingQuery, const UE::InstanceLODOverrides::FOverrides& InstanceLODOverrides)
{
	const FDesiredLODLevel DesiredLODLevel = PrimitiveSceneProxy->GetDesiredLODLevel_RenderThread(&View);
	// Always perform this first, since it will also calculate culling results that are needed for rendering (not just LOD selection).
	TOptional<FLODMask> InstanceLODMask;
	if (SceneCullingQuery)
	{
		InstanceLODMask = SceneCullingQuery->ComputeCulling(StaticMeshesEntry, ScenePrimitiveId, Bounds, View, ViewForcedLODLevel, DesiredLODLevel, ViewLODScale);
	}

	check(DesiredLODLevel.LOD >= 0);
	FLODMask LODToRender;
	if (DesiredLODLevel.IsFixed())
	{
		LODToRender.SetLOD(DesiredLODLevel.LOD);
	}
	else if (InstanceLODMask.IsSet())
	{
		LODToRender = InstanceLODMask.GetValue();
	}
	else
	{
		float MeshScreenSizeSquared = 0.0f;
		// TODO: Clean up PrimitiveSceneInfo->GpuLodInstanceRadius
		LODToRender = ComputeLODForMeshes(StaticMeshesEntry.Relevances, View, Bounds.Origin, Bounds.SphereRadius, PrimitiveSceneInfo->GpuLodInstanceRadius, ViewForcedLODLevel, MeshScreenSizeSquared, DesiredLODLevel.LOD, ViewLODScale);
	}

	// Instance culling draws each instance at its own LOD, so every LOD the instances use is drawn. A culled primitive (invalid mask) stays culled.
	const UE::InstanceLODOverrides::FRange InstanceLODRange = InstanceLODOverrides.GetRange(ScenePrimitiveId);
	if (LODToRender.IsValid() && !InstanceLODRange.IsEmpty())
	{
		LODToRender.SetLODRange(InstanceLODRange.Min, InstanceLODRange.Max);
	}
	return LODToRender;
}

void FRelevancePacket::ComputeRelevance(FDynamicPrimitiveIndexList& DynamicPrimitiveIndexList)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(ComputeViewRelevance);
	SCOPE_CYCLE_COUNTER(STAT_ComputeViewRelevance);

	CombinedShadingModelMask = 0;
	SubstrateUintPerPixel = 0;
	SubstrateTileTypeMask = 0;
	bUsesAnisotropy = false;
	SubstrateClosureCountMask = 0;
	bSceneHasSkyMaterial = 0;
	bHasSingleLayerWaterMaterial = 0;
	bUsesSecondStageDepthPass = 0;
	bUsesGlobalDistanceField = false;
	bUsesLightingChannels = false;
	bTranslucentSurfaceLighting = false;
	const EShadingPath ShadingPath = GetFeatureLevelShadingPath(Scene.GetFeatureLevel());
	const bool bHairStrandsEnabled = IsHairStrandsEnabled(EHairStrandsShaderType::All, Scene.GetShaderPlatform());
	const bool bIsLumenTranslucencyRadianceCacheEnabled = ShouldRenderLumenDiffuseGI(&Scene, View);
	const bool bIsTLVUsingVoxelMarking = IsTranslucencyLightingVolumeUsingVoxelMarking();
	const bool bIsFrontLayerTranslucencyEnabled = ShouldRenderFrontLayerTranslucency(View);
	// Non-Nanite AVBOIT: the extinction splat, the exact front layer, and the opt-out list (AVBOIT::FAVBOITOptOutMeshBatch).
	const bool bIsAVBOITNonNaniteEnabled = AVBOIT::IsEnabled(View) && AVBOIT::IsNonNaniteTranslucencyEnabled();
	const bool bIsAVBOITExtinctionEnabled = bIsAVBOITNonNaniteEnabled;
	const bool bIsAVBOITFrontLayerEnabled = bIsAVBOITNonNaniteEnabled && AVBOIT::IsExactFrontLayerEnabled();

	int32 NumVisibleStaticMeshElements = 0;
	const FSceneViewState* ViewState = GetSceneViewState(View);
	const bool bMobileMaskedInEarlyPass = (ShadingPath == EShadingPath::Mobile) && Scene.GetEarlyZPassMode() == DDM_MaskedOnly;
	const bool bMobileBasePassAlwaysUsesCSM = (ShadingPath == EShadingPath::Mobile) && MobileBasePassAlwaysUsesCSM(Scene.GetShaderPlatform());
	const bool bVelocityPassWritesDepth = Scene.GetEarlyZPassMode() == DDM_AllOpaqueNoVelocity;
	const bool bIsTranslucentHoldoutEnabled = IsPrimitiveAlphaHoldoutEnabled(View);
	const bool bIsTranslucentClippedDepthEnabled = NeedTSRTranslucentClippedDepthPass(View);
	const bool bHLODActive = Scene.GetExtension<FLODHierarchySceneExtension>().IsActive();
	const bool bUsingSingleLayerWaterFallback = IsUsingSingleLayerWaterFallback(View.GetShaderPlatform());
	const bool bSkipAlwaysVisible = Scene.ShouldSkipAlwaysVisible();
	const UE::InstanceLODOverrides::FOverrides InstanceLODOverrides = UE::InstanceLODOverrides::Get(Scene);
	const bool bAllowOverlayDistanceCull = !View.Family->EngineShowFlags.As<FPrimitiveShowFlags>().DistanceCulledPrimitives;
	const FHLODVisibilityState* const HLODState = bHLODActive && ViewState ? &ViewState->HLODVisibilityState : nullptr;
	float MaxDrawDistanceScale = GetCachedScalabilityCVars().ViewDistanceScale;
	MaxDrawDistanceScale *= GetCachedScalabilityCVars().CalculateFieldOfViewDistanceScale(View.DesiredFOV);
	
	const auto AddEditorDynamicPrimitive = [this, &DynamicPrimitiveIndexList](SceneData::FPrimitiveId InScenePrimitiveId)
	{
#if WITH_EDITOR
		if (GIsEditor)
		{
			++NumVisibleDynamicEditorPrimitives;

			if (DynamicPrimitiveViewMasks)
			{
				FPlatformAtomics::InterlockedOr((volatile int8*)&DynamicPrimitiveViewMasks->EditorPrimitives[InScenePrimitiveId], ViewBit);
			}
			else
			{
				DynamicPrimitiveIndexList.EditorPrimitives.Emplace(InScenePrimitiveId.Index, ViewBit);
			}
		}
#endif
	};

	const auto AddDynamicPrimitive = [this, &DynamicPrimitiveIndexList](SceneData::FPrimitiveId InScenePrimitiveId)
	{
		++NumVisibleDynamicPrimitives;

		if (DynamicPrimitiveViewMasks)
		{
			FPlatformAtomics::InterlockedOr((volatile int8*)&DynamicPrimitiveViewMasks->Primitives[InScenePrimitiveId], ViewBit);
		}
		else
		{
			DynamicPrimitiveIndexList.Primitives.Emplace(InScenePrimitiveId.Index, ViewBit);
		}
	};

	const auto SceneInfos = Scene.PrimitiveData.SceneInfos.GetReadView();
	const auto ScenePrimitiveBounds = Scene.PrimitiveData.PrimitiveBounds.GetReadView();
	const auto PrimitiveSceneProxies = Scene.PrimitiveData.PrimitiveSceneProxies.GetReadView();
	const auto ScenePrimitiveFlagsCompact = Scene.PrimitiveData.PrimitiveFlagsCompact.GetReadView();
	const auto InstanceDataAllocations = Scene.PrimitiveData.InstanceDataAllocations.GetReadView();
	const auto StaticMeshReadContext = Scene.GetExtension<FStaticMeshSceneExtension>().GetReadContext();

	for (int32 InputPrimsIndex = 0; InputPrimsIndex < Input.Prims.Num(); ++InputPrimsIndex)
	{
		const SceneData::FPrimitiveId ScenePrimitiveId = Input.Prims[InputPrimsIndex];

		if (InputPrimsIndex + 1 < Input.Prims.Num())
		{
			const SceneData::FPrimitiveId NextScenePrimitiveId = Input.Prims[InputPrimsIndex + 1];

			// Prefetch the next primitive / proxy pair and its static mesh entries for the next loop.
			FPlatformMisc::Prefetch(SceneInfos[NextScenePrimitiveId]);
			FPlatformMisc::Prefetch(PrimitiveSceneProxies[NextScenePrimitiveId]);
			FPlatformMisc::Prefetch(&StaticMeshReadContext.StaticMeshes[NextScenePrimitiveId]);
			FPlatformMisc::Prefetch(&StaticMeshReadContext.StaticMeshCommandInfos[NextScenePrimitiveId]);
		}

		FPrimitiveSceneInfo* PrimitiveSceneInfo = SceneInfos[ScenePrimitiveId];
		FPrimitiveViewRelevance& ViewRelevance = const_cast<FPrimitiveViewRelevance&>(View.PrimitiveViewRelevanceMap[ScenePrimitiveId]);

		const FPrimitiveSceneProxy* PrimitiveSceneProxy = PrimitiveSceneProxies[ScenePrimitiveId];
		const FStaticMeshSceneExtension::FStaticMeshes& StaticMeshesEntry = StaticMeshReadContext.StaticMeshes[ScenePrimitiveId];

		// Prefetch the scene data and static mesh relevance array now while we call GetViewRelevance to reduce memory waits.
		FPlatformMisc::Prefetch(StaticMeshesEntry.Relevances.GetData());
		FPlatformMisc::Prefetch(PrimitiveSceneInfo->GetSceneData());

		ViewRelevance = PrimitiveSceneProxy->GetViewRelevance(&View);
		ViewRelevance.bInitializedThisFrame = true;

		const bool bStaticRelevance = ViewRelevance.bStaticRelevance;
		const bool bDrawRelevance = ViewRelevance.bDrawRelevance;
		const bool bDynamicRelevance = ViewRelevance.bDynamicRelevance;
		const bool bShadowRelevance = ViewRelevance.bShadowRelevance;
		const bool bEditorRelevance = ViewRelevance.bEditorPrimitiveRelevance;
		const bool bTranslucentRelevance = ViewRelevance.HasTranslucency();
		const bool bHairStrandsRelevance = bHairStrandsEnabled && ViewRelevance.bHairStrands;
		// Filter out hair strands geometry, as custom depth is handled in a custom manner. This is only for hair strands, hair cards/meshes use the regular path. 
		// Use !bRenderInMainPass as a discriminant for filtering only hair strands geometry.
		const bool bIsCompatibleWithCustomDepth = !(bHairStrandsRelevance && !ViewRelevance.bRenderInMainPass);

		if (View.bIsReflectionCapture && !PrimitiveSceneProxy->IsVisibleInReflectionCaptures())
		{
			NotDrawRelevant.AddPrim(ScenePrimitiveId);
			continue;
		}

		if (bStaticRelevance && (bDrawRelevance || bShadowRelevance))
		{
			const FPrimitiveBounds& Bounds = ScenePrimitiveBounds[ScenePrimitiveId];
			const bool bIsPrimitiveDistanceCullFading = View.PrimitiveFadeUniformBufferMap[ScenePrimitiveId];

			const FLODMask LODToRender = ComputePrimitiveMeshLODs(View, ViewData.ForcedLODLevel, ViewData.LODScale, StaticMeshesEntry, PrimitiveSceneProxy, PrimitiveSceneInfo, ScenePrimitiveId, Bounds.BoxSphereBounds, SceneCullingQuery, InstanceLODOverrides);
			const UE::InstanceLODOverrides::FRange InstanceLODRange = InstanceLODOverrides.GetRange(ScenePrimitiveId);
			PrimitivesLODMask.AddPrim(FRelevancePacket::FPrimitiveLODMask(ScenePrimitiveId, LODToRender));

			const bool bIsHLODFading = HLODState ? HLODState->IsNodeFading(ScenePrimitiveId) : false;
			const bool bIsHLODFadingOut = HLODState ? HLODState->IsNodeFadingOut(ScenePrimitiveId) : false;
			const bool bIsLODDithered = LODToRender.IsDithered();
			const bool bIsLODRange = LODToRender.IsLODRange();

			float DistanceSquared = (Bounds.BoxSphereBounds.Origin - ViewData.ViewOrigin).SizeSquared();
			const float LODFactorDistanceSquared = DistanceSquared * FMath::Square(ViewData.LODScale);
			const bool bDrawDepthOnly = ViewData.bFullEarlyZPass || ((ShadingPath != EShadingPath::Mobile) && (FMath::Square(Bounds.BoxSphereBounds.SphereRadius) > GMinScreenRadiusForDepthPrepass * GMinScreenRadiusForDepthPrepass * LODFactorDistanceSquared));

			const FStaticMeshSceneExtension::FStaticMeshCommandInfos& CommandInfosEntry = StaticMeshReadContext.StaticMeshCommandInfos[ScenePrimitiveId];
			const FMeshDrawCommandPrimitiveIdInfo PrimitiveIdInfo(ScenePrimitiveId, InstanceDataAllocations[ScenePrimitiveId].InstanceSceneDataOffset);
			const bool bSkipNaniteMesh = ScenePrimitiveFlagsCompact[ScenePrimitiveId].bIsNaniteMesh && bSkipAlwaysVisible;

			const int32 NumStaticMeshes = StaticMeshesEntry.Relevances.Num();
			for (int32 MeshIndex = 0; MeshIndex < NumStaticMeshes; MeshIndex++)
			{
				const FStaticMeshBatchRelevance& StaticMeshRelevance = StaticMeshesEntry.Relevances[MeshIndex];
				const FStaticMeshBatch& StaticMesh = StaticMeshesEntry.Meshes[MeshIndex];

				if (StaticMeshRelevance.bOverlayMaterial && bAllowOverlayDistanceCull)
				{
					// Overlay mesh can have its own cull distance that is shorter than primitive cull distance
					float OverlayMaterialMaxDrawDistance = GOverlayMaterialMaxDrawDistanceOverride > 0.0f ? GOverlayMaterialMaxDrawDistanceOverride : StaticMeshRelevance.ScreenSize;
					if (OverlayMaterialMaxDrawDistance > 0.f && OverlayMaterialMaxDrawDistance != FLT_MAX)
					{
						if (DistanceSquared > FMath::Square(OverlayMaterialMaxDrawDistance * MaxDrawDistanceScale))
						{
							// distance culled
							continue;
						}
					}
				}

				int8 StaticMeshLODIndex = StaticMeshRelevance.GetLODIndex();
				if (LODToRender.ContainsLOD(StaticMeshLODIndex))
				{
					uint8 MarkMask = 0;
					bool bHiddenByHLODFade = false; // Hide mesh LOD levels that HLOD is substituting

					if (bIsHLODFading)
					{
						if (bIsHLODFadingOut)
						{
							if (bIsLODDithered && LODToRender.LODIndex1 == StaticMeshLODIndex)
							{
								bHiddenByHLODFade = true;
							}
							else
							{
								MarkMask |= EMarkMaskBits::StaticMeshFadeOutDitheredLODMapMask;
							}
						}
						else
						{
							if (bIsLODDithered && LODToRender.LODIndex0 == StaticMeshLODIndex)
							{
								bHiddenByHLODFade = true;
							}
							else
							{
								MarkMask |= EMarkMaskBits::StaticMeshFadeInDitheredLODMapMask;
							}
						}
					}
					else if (bIsLODDithered)
					{
						if (LODToRender.LODIndex0 == StaticMeshLODIndex)
						{
							MarkMask |= EMarkMaskBits::StaticMeshFadeOutDitheredLODMapMask;
						}
						else
						{
							MarkMask |= EMarkMaskBits::StaticMeshFadeInDitheredLODMapMask;
						}
					}

					// Don't cache if it requires per view per mesh state for LOD dithering or distance cull fade.
					const bool bIsMeshDitheringLOD = StaticMeshRelevance.bDitheredLODTransition && (MarkMask & (EMarkMaskBits::StaticMeshFadeOutDitheredLODMapMask | EMarkMaskBits::StaticMeshFadeInDitheredLODMapMask));
					const bool bCanCache = !bIsPrimitiveDistanceCullFading && !bIsMeshDitheringLOD;

					// When we apply LOD selection on GPU we submit a range of LODs and then cull each one according to screen size.
					// At both ends of a LOD range we only want to cull by screen size in one direction. This ensures that all possible screen sizes map to one LOD in the range.
					EMeshDrawCommandCullingPayloadFlags CullingPayloadFlags = EMeshDrawCommandCullingPayloadFlags::Default;
					CullingPayloadFlags |= bIsLODRange && !LODToRender.IsMaxLODInRange(StaticMeshRelevance.GetLODIndex()) ? EMeshDrawCommandCullingPayloadFlags::MinScreenSizeCull : (EMeshDrawCommandCullingPayloadFlags)0;
					CullingPayloadFlags |= bIsLODRange && !LODToRender.IsMinLODInRange(StaticMeshRelevance.GetLODIndex()) ? EMeshDrawCommandCullingPayloadFlags::MaxScreenSizeCull : (EMeshDrawCommandCullingPayloadFlags)0;

					const FAddCommandsForMeshContext MeshContext
					{
						StaticMeshReadContext.StaticMeshSceneExtension,
						CommandInfosEntry,
						StaticMeshRelevance,
						StaticMesh,
						PrimitiveIdInfo,
						ShadingPath,
						MeshIndex,
						CullingPayloadFlags,
						bCanCache,
						bSkipNaniteMesh,
					};

					if (ViewRelevance.bDrawRelevance)
					{
						if ((StaticMeshRelevance.bUseForMaterial || StaticMeshRelevance.bUseAsOccluder)
							&& (ViewRelevance.bRenderInMainPass || ViewRelevance.bRenderCustomDepth || ViewRelevance.bRenderInDepthPass)
							&& !bHiddenByHLODFade)
						{
							// Add velocity commands first to track for case where velocity pass writes depth.
							bool bIsMeshInVelocityPass = false;
							if (StaticMeshRelevance.bUseForMaterial && ViewRelevance.bRenderInMainPass)
							{
								if (ViewRelevance.HasVelocity())
								{
									if (FVelocityMeshProcessor::ViewHasVelocity(View))
									{
										if (ViewRelevance.bVelocityRelevance &&
											FOpaqueVelocityMeshProcessor::PrimitiveCanHaveVelocity(View.GetShaderPlatform(), PrimitiveSceneProxy) &&
											FOpaqueVelocityMeshProcessor::PrimitiveHasVelocityForFrame(View.GetShaderPlatform(), PrimitiveSceneProxy))
										{
											DrawCommandPacket.AddCommandsForMesh(MeshContext, EMeshPass::Velocity);
											bIsMeshInVelocityPass = true;

											if (PrimitiveSceneProxy->AnyMaterialUsesMotionVectorWorldOffset())
											{
												bUsesMotionVectorWorldOffset = true;
											}
										}

										if (ViewRelevance.bOutputsTranslucentVelocity &&
											FTranslucentVelocityMeshProcessor::PrimitiveCanHaveVelocity(View.GetShaderPlatform(), PrimitiveSceneProxy) &&
											FTranslucentVelocityMeshProcessor::PrimitiveHasVelocityForFrame(PrimitiveSceneProxy))
										{
											DrawCommandPacket.AddCommandsForMesh(MeshContext, EMeshPass::TranslucentVelocity);
											
											// Only Before DoF Translucency needs this pass
											const bool bAnyMaterialUsesTemporalResponsiveness = PrimitiveSceneProxy->AnyMaterialUsesTemporalResponsiveness();
											if (ViewRelevance.bNormalTranslucency && bIsTranslucentClippedDepthEnabled && bAnyMaterialUsesTemporalResponsiveness)
											{
												DrawCommandPacket.AddCommandsForMesh(MeshContext, EMeshPass::TranslucentVelocityClippedDepth);
											}
										}
									}
								}
							}

							// Add depth commands.
							if (StaticMeshRelevance.bUseForDepthPass && (bDrawDepthOnly || (bMobileMaskedInEarlyPass && ViewRelevance.bMasked)))
							{
								if (!(bIsMeshInVelocityPass && bVelocityPassWritesDepth))
								{
									if (ViewRelevance.bRenderInSecondStageDepthPass && ShadingPath != EShadingPath::Mobile)
									{
										DrawCommandPacket.AddCommandsForMesh(MeshContext, EMeshPass::SecondStageDepthPass);
									}
									else
									{
										DrawCommandPacket.AddCommandsForMesh(MeshContext, EMeshPass::DepthPass);
									}
								}
#if RHI_RAYTRACING
								// Only used by ray traced shadows
								if (IsRayTracingEnabled() && View.bHasRayTracingShadows && View.IsRayTracingAllowedForView())
								{
									if (MarkMask & EMarkMaskBits::StaticMeshFadeOutDitheredLODMapMask)
									{
										DrawCommandPacket.AddCommandsForMesh(MeshContext, EMeshPass::DitheredLODFadingOutMaskPass);
									}
								}
#endif
							}

							// Mark static mesh as visible for rendering
							if (StaticMeshRelevance.bUseForMaterial && (ViewRelevance.bRenderInMainPass || ViewRelevance.bRenderCustomDepth))
							{
								// Specific logic for mobile packets
								if (ShadingPath == EShadingPath::Mobile)
								{
									if (StaticMeshRelevance.bUseSingleLayerWaterMaterial && !bUsingSingleLayerWaterFallback)
									{
										DrawCommandPacket.AddCommandsForMesh(MeshContext, EMeshPass::SingleLayerWaterPass);
									}
									// Skydome must not be added to base pass bucket
									else if (!StaticMeshRelevance.bUseSkyMaterial)
									{
										DrawCommandPacket.AddCommandsForMesh(MeshContext, EMeshPass::BasePass);
										if (!bMobileBasePassAlwaysUsesCSM)
										{
											DrawCommandPacket.AddCommandsForMesh(MeshContext, EMeshPass::MobileBasePassCSM);
										}
									}
									else
									{
										DrawCommandPacket.AddCommandsForMesh(MeshContext, EMeshPass::SkyPass);
									}
									// bUseSingleLayerWaterMaterial is added to BasePass on Mobile. No need to add it to SingleLayerWaterPass

									MarkMask |= EMarkMaskBits::StaticMeshVisibilityMapMask;
								}
								else // Regular shading path
								{
									DrawCommandPacket.AddCommandsForMesh(MeshContext, EMeshPass::BasePass);
									MarkMask |= EMarkMaskBits::StaticMeshVisibilityMapMask;

									if (StaticMeshRelevance.bUseSkyMaterial)
									{
										DrawCommandPacket.AddCommandsForMesh(MeshContext, EMeshPass::SkyPass);
									}
									if (StaticMeshRelevance.bUseSingleLayerWaterMaterial)
									{
										DrawCommandPacket.AddCommandsForMesh(MeshContext, EMeshPass::SingleLayerWaterPass);
										DrawCommandPacket.AddCommandsForMesh(MeshContext, EMeshPass::SingleLayerWaterDepthPrepass);

										if (PrimitiveSceneProxy->AnyMaterialUsesMotionVectorWorldOffset())
										{
											bSLWUsesMotionVectorWorldOffset = true;
										}
									}
								}

								if (StaticMeshRelevance.bUseAnisotropy)
								{
									DrawCommandPacket.AddCommandsForMesh(MeshContext, EMeshPass::AnisotropyPass);
								}

								if (ViewRelevance.bRenderCustomDepth && bIsCompatibleWithCustomDepth)
								{
									DrawCommandPacket.AddCommandsForMesh(MeshContext, EMeshPass::CustomDepth);
								}

								if (bAddLightmapDensityCommands)
								{
									DrawCommandPacket.AddCommandsForMesh(MeshContext, EMeshPass::LightmapDensity);
								}
#if !(UE_BUILD_SHIPPING || UE_BUILD_TEST)
								if (bAddDebugViewModeCommands)
								{
									DrawCommandPacket.AddCommandsForMesh(MeshContext, EMeshPass::DebugViewMode);
								}
#endif

#if WITH_EDITOR
								if (StaticMeshRelevance.bSelectable)
								{
									if (View.bAllowTranslucentPrimitivesInHitProxy)
									{
										DrawCommandPacket.AddCommandsForMesh(MeshContext, EMeshPass::HitProxy);
									}
									else
									{
										DrawCommandPacket.AddCommandsForMesh(MeshContext, EMeshPass::HitProxyOpaqueOnly);
									}
								}
#endif
								++NumVisibleStaticMeshElements;

								INC_DWORD_STAT_BY(STAT_StaticMeshTriangles, StaticMesh.GetNumPrimitives());
							}
						}

						if (StaticMeshRelevance.bUseForMaterial
							&& ViewRelevance.HasTranslucency()
							&& !ViewRelevance.bEditorPrimitiveRelevance
							&& ViewRelevance.bRenderInMainPass)
						{
							if (View.Family->AllowTranslucencyAfterDOF())
							{
								// With a before-DOF boundary, the Standard and AfterDOF pass processors pick the pass from the view distance, which cached commands can't do.
								FAddCommandsForMeshContext AutoBeforeDOFMeshContext = MeshContext;
								AutoBeforeDOFMeshContext.bCanCache = MeshContext.bCanCache && View.AutoBeforeDOFTranslucencyBoundary <= 0.0f;

								if ((ViewRelevance.bNormalTranslucency || (View.AutoBeforeDOFTranslucencyBoundary > 0.0f && ViewRelevance.bSeparateTranslucency)))
								{
									DrawCommandPacket.AddCommandsForMesh(AutoBeforeDOFMeshContext, EMeshPass::TranslucencyStandard);
								}

								if ((ViewRelevance.bNormalTranslucency || (View.AutoBeforeDOFTranslucencyBoundary > 0.0f && ViewRelevance.bSeparateTranslucency)) && ViewRelevance.bTranslucencyModulate && View.Family->AllowStandardTranslucencySeparated())
								{
									DrawCommandPacket.AddCommandsForMesh(MeshContext, EMeshPass::TranslucencyStandardModulate);
								}

								if (ViewRelevance.bSeparateTranslucency)
								{
									DrawCommandPacket.AddCommandsForMesh(AutoBeforeDOFMeshContext, EMeshPass::TranslucencyAfterDOF);
								}

								if (ViewRelevance.bSeparateTranslucency && ViewRelevance.bTranslucencyModulate)
								{
									DrawCommandPacket.AddCommandsForMesh(AutoBeforeDOFMeshContext, EMeshPass::TranslucencyAfterDOFModulate);
								}

								if (ViewRelevance.bPostMotionBlurTranslucency)
								{
									DrawCommandPacket.AddCommandsForMesh(MeshContext, EMeshPass::TranslucencyAfterMotionBlur);
								}
							}
							else
							{
								// Otherwise, everything is rendered in a single bucket. This is not related to whether DOF is currently enabled or not.
								// When using all translucency, Standard and AfterDOF are sorted together instead of being rendered like 2 buckets.
								DrawCommandPacket.AddCommandsForMesh(MeshContext, EMeshPass::TranslucencyAll);
							}

							if (bIsTranslucentHoldoutEnabled)
							{
								DrawCommandPacket.AddCommandsForMesh(MeshContext, EMeshPass::TranslucencyHoldout);
							}

							if ((ViewRelevance.bTranslucentSurfaceLighting && bIsLumenTranslucencyRadianceCacheEnabled) || bIsTLVUsingVoxelMarking)
							{
								DrawCommandPacket.AddCommandsForMesh(MeshContext, EMeshPass::LumenTranslucencyRadianceCacheMark);
							}

							if (ViewRelevance.bTranslucentSurfaceLighting && bIsFrontLayerTranslucencyEnabled)
							{
								DrawCommandPacket.AddCommandsForMesh(MeshContext, EMeshPass::FrontLayerTranslucencyGBuffer);
							}

							if (ViewRelevance.bDistortion)
							{
								DrawCommandPacket.AddCommandsForMesh(MeshContext, EMeshPass::Distortion);
							}

							if (bIsAVBOITExtinctionEnabled)
							{
								DrawCommandPacket.AddCommandsForMesh(MeshContext, EMeshPass::AVBOITExtinction);
							}

							if (bIsAVBOITFrontLayerEnabled)
							{
								DrawCommandPacket.AddCommandsForMesh(MeshContext, EMeshPass::AVBOITFrontLayer);
							}

							// Materials opting out of AVBOIT: drawn conventionally by a per-bucket pass built from this list. Depth weighted ones need
							// AVBOIT even in views with nothing to splat.
							EMaterialOITWeights OITWeights;
							if (bIsAVBOITNonNaniteEnabled && AVBOIT::GetMeshBatchOITWeights(StaticMesh, View.FeatureLevel, OITWeights))
							{
								if (OITWeights == EMaterialOITWeights::None)
								{
									AVBOITOptOutMeshBatches.Add({ &StaticMesh, PrimitiveSceneProxy, StaticMesh.Id, MeshContext.CullingPayloadFlags });
								}
								bAVBOITHasDepthWeightedMeshes |= OITWeights == EMaterialOITWeights::Depth;
							}
						}

#if WITH_EDITOR
						if (ViewRelevance.bEditorVisualizeLevelInstanceRelevance)
						{
							DrawCommandPacket.AddCommandsForMesh(MeshContext, EMeshPass::EditorLevelInstance);
						}

						if (ViewRelevance.bEditorStaticSelectionRelevance)
						{
							DrawCommandPacket.AddCommandsForMesh(MeshContext, EMeshPass::EditorSelection);
						}
#endif

						const bool bSubmitsToUnculledPasses = InstanceLODRange.IsDrawnWithoutInstanceCulling(StaticMeshLODIndex);

						if (bSubmitsToUnculledPasses && ViewRelevance.bHasVolumeMaterialDomain)
						{
							if (ShouldRenderMeshBatchWithHeterogeneousVolumes(&StaticMesh, PrimitiveSceneProxy, View.FeatureLevel))
							{
								HeterogeneousVolumesMeshBatches.AddUninitialized(1);
								FVolumetricMeshBatch& BatchAndProxy = HeterogeneousVolumesMeshBatches.Last();
								BatchAndProxy.Mesh = &StaticMesh;
								BatchAndProxy.Proxy = PrimitiveSceneProxy;
							}
							else
							{
								VolumetricMeshBatches.AddUninitialized(1);
								FVolumetricMeshBatch& BatchAndProxy = VolumetricMeshBatches.Last();
								BatchAndProxy.Mesh = &StaticMesh;
								BatchAndProxy.Proxy = PrimitiveSceneProxy;
							}
						}

						if (bSubmitsToUnculledPasses && ViewRelevance.bUsesSkyMaterial)
						{
							SkyMeshBatches.AddUninitialized(1);
							FSkyMeshBatch& BatchAndProxy = SkyMeshBatches.Last();
							BatchAndProxy.Mesh = &StaticMesh;
							BatchAndProxy.Proxy = PrimitiveSceneProxy;
							BatchAndProxy.bVisibleInMainPass = ViewRelevance.bRenderInMainPass;
							BatchAndProxy.bVisibleInRealTimeSkyCapture = PrimitiveSceneInfo->bVisibleInRealTimeSkyCapture;
						}

						if (bSubmitsToUnculledPasses && ViewRelevance.HasTranslucency() && PrimitiveSceneProxy->SupportsSortedTriangles()) // Need to check material as well
						{
							SortedTrianglesMeshBatches.AddUninitialized(1);
							FSortedTrianglesMeshBatch& BatchAndProxy = SortedTrianglesMeshBatches.Last();
							BatchAndProxy.Mesh = &StaticMesh;
							BatchAndProxy.Proxy = PrimitiveSceneProxy;
						}

						// FIXME: Now if a primitive has one batch with a decal material all primitive mesh batches will be added as decals
						// Because ViewRelevance is a sum of all material relevances in the primitive
						if (ViewRelevance.bRenderInMainPass && ViewRelevance.bDecal && StaticMeshRelevance.bUseForMaterial)
						{
							for (uint8 DecalRenderTargetMode = 0; DecalRenderTargetMode < (uint8)EDecalRenderTargetMode::Num; ++DecalRenderTargetMode)
							{
								if (DecalRendering::IsCompatibleWithRenderTargetMode(StaticMeshRelevance.DecalRenderTargetModeMask, (EDecalRenderTargetMode)DecalRenderTargetMode))
								{
									EMeshPass::Type DecalMeshPassType = DecalRendering::GetMeshPassType((EDecalRenderTargetMode)DecalRenderTargetMode);
									DrawCommandPacket.AddCommandsForMesh(MeshContext, DecalMeshPassType);
								}
							}
						}
					}

					if (MarkMask)
					{
						MarkMasks[StaticMeshRelevance.Id] = MarkMask;
					}
				}
			}
		}

		if (!bDrawRelevance)
		{
			NotDrawRelevant.AddPrim(ScenePrimitiveId);
			continue;
		}

		if (bEditorRelevance)
		{
			AddEditorDynamicPrimitive(ScenePrimitiveId);
		}
		else if(bDynamicRelevance)
		{
			AddDynamicPrimitive(ScenePrimitiveId);

			if (ViewRelevance.bHasSimpleLights)
			{
				VisibleDynamicPrimitivesWithSimpleLights.AddPrim(PrimitiveSceneInfo);
			}
		}
		// Filter with !bStaticRelevance to avoid regular/non-strands geometry to be added two times.
		else if (!bStaticRelevance && bHairStrandsRelevance)
		{
			AddDynamicPrimitive(ScenePrimitiveId);
		}

		if (bTranslucentRelevance && !bEditorRelevance && ViewRelevance.bRenderInMainPass)
		{
			if (View.Family->AllowTranslucencyAfterDOF())
			{
				if ((ViewRelevance.bNormalTranslucency || (View.AutoBeforeDOFTranslucencyBoundary > 0.0f && ViewRelevance.bSeparateTranslucency)))
				{
					TranslucentPrimCount.Add(ETranslucencyPass::TPT_TranslucencyStandard, ViewRelevance.bUsesSceneColorCopy);
				}

				if ((ViewRelevance.bNormalTranslucency || (View.AutoBeforeDOFTranslucencyBoundary > 0.0f && ViewRelevance.bSeparateTranslucency)) && ViewRelevance.bTranslucencyModulate && View.Family->AllowStandardTranslucencySeparated())
				{
					TranslucentPrimCount.Add(ETranslucencyPass::TPT_TranslucencyStandardModulate, ViewRelevance.bUsesSceneColorCopy);
				}

				if (ViewRelevance.bSeparateTranslucency)
				{
					TranslucentPrimCount.Add(ETranslucencyPass::TPT_TranslucencyAfterDOF, ViewRelevance.bUsesSceneColorCopy);
				}

				if (ViewRelevance.bSeparateTranslucency && ViewRelevance.bTranslucencyModulate)
				{
					TranslucentPrimCount.Add(ETranslucencyPass::TPT_TranslucencyAfterDOFModulate, ViewRelevance.bUsesSceneColorCopy);
				}

				if (ViewRelevance.bPostMotionBlurTranslucency)
				{
					TranslucentPrimCount.Add(ETranslucencyPass::TPT_TranslucencyAfterMotionBlur, ViewRelevance.bUsesSceneColorCopy);
				}
			}
			else // Otherwise, everything is rendered in a single bucket. This is not related to whether DOF is currently enabled or not.
			{
				// When using all translucency, Standard and AfterDOF are sorted together instead of being rendered like 2 buckets.
				TranslucentPrimCount.Add(ETranslucencyPass::TPT_AllTranslucency, ViewRelevance.bUsesSceneColorCopy);
			}
			
			if (bIsTranslucentHoldoutEnabled)
			{
				TranslucentPrimCount.Add(ETranslucencyPass::TPT_TranslucencyHoldout, true); // use scene copy
			}

			if (ViewRelevance.bDistortion)
			{
				bHasDistortionPrimitives = true;
			}
		}

		CombinedShadingModelMask |= ViewRelevance.ShadingModelMask;
		SubstrateUintPerPixel = FMath::Max(SubstrateUintPerPixel, uint8(ViewRelevance.SubstrateUintPerPixel));
		SubstrateTileTypeMask |= ViewRelevance.SubstrateTileTypeMask;
		bUsesAnisotropy |= ViewRelevance.bUsesAnisotropy;
		SubstrateClosureCountMask |= ViewRelevance.SubstrateClosureCountMask;
		bUsesGlobalDistanceField |= ViewRelevance.bUsesGlobalDistanceField;
		bUsesLightingChannels |= ViewRelevance.bUsesLightingChannels;
		bTranslucentSurfaceLighting |= ViewRelevance.bTranslucentSurfaceLighting;
		bUsesCustomDepth |= (ViewRelevance.CustomDepthStencilUsageMask & 1) > 0;
		bUsesCustomStencil |= (ViewRelevance.CustomDepthStencilUsageMask & (1 << 1)) > 0;
		bSceneHasSkyMaterial |= ViewRelevance.bUsesSkyMaterial;
		bHasSingleLayerWaterMaterial |= ViewRelevance.bUsesSingleLayerWaterMaterial;
		bUsesSecondStageDepthPass |= ViewRelevance.bRenderInSecondStageDepthPass && ShadingPath!=EShadingPath::Mobile;

		if (ViewRelevance.bRenderCustomDepth && bIsCompatibleWithCustomDepth)
		{
			bHasCustomDepthPrimitives = true;
			CustomDepthStencilValues.Add(PrimitiveSceneInfo->Proxy->GetCustomDepthStencilValue());

			if (ScenePrimitiveFlagsCompact[ScenePrimitiveId].bIsNaniteMesh)
			{
				NaniteCustomDepthInstances.AddPrim(
					FPrimitiveInstanceRange {
						ScenePrimitiveId,
						PrimitiveSceneInfo->GetInstanceSceneDataOffset(),
						PrimitiveSceneInfo->GetNumInstanceSceneDataEntries()
					}
				);
			}
		}

		extern bool GUseTranslucencyShadowDepths;
		if (GUseTranslucencyShadowDepths && ViewRelevance.bTranslucentSelfShadow)
		{
			TranslucentSelfShadowPrimitives.AddPrim(ScenePrimitiveId);
		}

		PrimitiveSceneInfo->LastRenderTime = CurrentWorldTime;

		// Update the last component render time only if we know for certain the primitive is un-occluded.
		if ((View.PrimitiveDefinitelyUnoccludedMap[ScenePrimitiveId].AtomicGet() || View.Family->EngineShowFlags.As<FPrimitiveShowFlags>().Wireframe) && !PrimitiveSceneProxy->IsAlwaysVisible())
		{
			const bool bUpdateLastRenderTimeOnScreen = true;
			PrimitiveSceneInfo->UpdateComponentLastRenderTime(CurrentWorldTime, bUpdateLastRenderTimeOnScreen);
		}

		// Cache the nearest reflection proxy if needed
		{
			const FReflectionEnvironmentSceneExtension& ReflectionExtension = Scene.GetExtension<FReflectionEnvironmentSceneExtension>();
			if (ReflectionExtension.NeedsCachedReflectionCaptureUpdate(PrimitiveSceneInfo->GetSceneDataId()))
			{
				// mobile should not have any outstanding reflection capture update requests at this point, except for when lighting isn't rebuilt
				ReflectionExtension.CacheReflectionCaptures(PrimitiveSceneInfo);
			}
		}

		const FIndirectLightingSceneExtension* IndirectLightingExtension = Scene.GetExtensionPtr<FIndirectLightingSceneExtension>();
		if (IndirectLightingExtension && IndirectLightingExtension->NeedsBufferUpdate(PrimitiveSceneInfo->GetSceneDataId()))
		{
			DirtyIndirectLightingCacheBufferPrimitives.AddPrim(PrimitiveSceneInfo);
		}
	}

#if STATS
	FViewInfo& WriteView = const_cast<FViewInfo&>(View);
	static_assert(sizeof(WriteView.NumVisibleStaticMeshElements) == sizeof(int32), "Atomic is the wrong size");
	FPlatformAtomics::InterlockedAdd((volatile int32*)&WriteView.NumVisibleStaticMeshElements, NumVisibleStaticMeshElements);
#endif
}

///////////////////////////////////////////////////////////////////////////////

FComputeAndMarkRelevance::FComputeAndMarkRelevance(FVisibilityTaskData& InTaskData, FScene& InScene, FViewInfo& InView, uint8 InViewIndex, const UE::Tasks::FTask& InPrerequisitesTask)
	: TaskData(InTaskData)
	, Scene(InScene)
	, View(InView)
	, ViewCommands(TaskData.DynamicMeshElements.ViewCommandsPerView[InViewIndex])
	, ViewIndex(InViewIndex)
	, ViewData(View)
	, NumMeshes(Scene.GetExtension<FStaticMeshSceneExtension>().GetMaxStaticMeshIndex())
	, NumPrimitivesPerPacket(InTaskData.TaskConfig.Relevance.NumPrimitivesPerPacket)
	, PrerequisitesTask(InPrerequisitesTask)
	, bLaunchOnAddPrimitive(TaskData.TaskConfig.Schedule == EVisibilityTaskSchedule::Parallel)
	, bFinished(!bLaunchOnAddPrimitive)
{
	if (FSceneCullingRenderer* SceneCullingRenderer = TaskData.SceneRenderer.GetSceneExtensionRendererPtr<FSceneCullingRenderer>())
	{
		SceneCullingQuery = SceneCullingRenderer->GetPrimaryViewHierarchicalCullingQuery(View.SceneRendererPrimaryViewId);
	}
	
	MarkMasks = (uint8*)TaskData.Allocator.Malloc(NumMeshes + 31, 8); // some padding to simplify the high speed transpose
	FMemory::Memzero(MarkMasks, NumMeshes + 31);
	Packets.Reserve(InTaskData.TaskConfig.Relevance.NumEstimatedPackets);
	CreateRelevancePacket();
}

void FComputeAndMarkRelevance::AddPrimitives(FPrimitiveIndexList&& PrimitiveIndexList)
{
	if (PrimitiveIndexList.Num() == NumPrimitivesPerPacket)
	{
		// Create a one-off packet that will take all the primitives.
		FRelevancePacket* Packet = CreateRelevancePacket();
		Packet->Input.Prims = MoveTemp(PrimitiveIndexList);

		if (bLaunchOnAddPrimitive)
		{
			Packet->LaunchComputeRelevanceTask();
		}

		// Put the previous last packet that was in progress back in the last slot.
		Swap(Packets[Packets.Num() - 1], Packets[Packets.Num() - 2]);
	}

	else
	{
		for (SceneData::FPrimitiveId Index : PrimitiveIndexList)
		{
			AddPrimitive(Index);
		}
	}
}

void FComputeAndMarkRelevance::AddPrimitive(SceneData::FPrimitiveId Index)
{
	FRelevancePacket* Packet = Packets.Last();

	if (Packet->Input.AddPrim(Index); Packet->Input.IsFull())
	{
		if (bLaunchOnAddPrimitive)
		{
			Packet->LaunchComputeRelevanceTask();
		}
		CreateRelevancePacket();
	}
}

void FComputeAndMarkRelevance::Finish(UE::Tasks::FTaskEvent& ComputeRelevanceTaskEvent)
{
	check(!bFinished);
	bFinished = true;

	SCOPED_NAMED_EVENT(FinishRelevance, FColor::Magenta);

	Packets.Last()->LaunchComputeRelevanceTask();

	for (FRelevancePacket* Packet : Packets)
	{
		if (Packet->bComputeRelevanceTaskLaunched)
		{
			ComputeRelevanceTaskEvent.AddPrerequisites(Packet->ComputeRelevanceTask);
		}
	}

	ComputeRelevanceTaskEvent.Trigger();
}

void FComputeAndMarkRelevance::Finalize()
{
	check(bFinished && !bFinalized);
	bFinalized = true;
	PrerequisitesTask.Wait();

	if (!bLaunchOnAddPrimitive)
	{
		// Packets computed here were not launched behind the relevance access prerequisites.
		TaskData.Tasks.RelevanceAccessPrerequisites.Wait();

		ParallelFor(Packets.Num(), [this](int32 Index)
		{
			FTaskTagScope Scope(ETaskTag::EParallelRenderingThread);
			SceneData::FTaskAccessScope AccessScope(TaskData.Tasks.RelevanceAccess);
			FDynamicPrimitiveIndexList DynamicPrimitiveIndexList;

			FRelevancePacket* Packet = Packets[Index];
			Packet->ComputeRelevance(DynamicPrimitiveIndexList);
		});
	}

	SCOPED_NAMED_EVENT(FinalizeRelevance, FColor::Magenta);

	{
		QUICK_SCOPE_CYCLE_COUNTER(STAT_ComputeAndMarkRelevanceForViewParallel_Finalize);

		for (int32 PassIndex = 0; PassIndex < EMeshPass::Num; PassIndex++)
		{
			int32 NumVisibleCachedMeshDrawCommands = 0;
			int32 NumDynamicBuildRequests = 0;
			int32 NumDynamicBuildFlags = 0;

			for (auto Packet : Packets)
			{
				NumVisibleCachedMeshDrawCommands += Packet->DrawCommandPacket.VisibleCachedDrawCommands[PassIndex].Num();
				NumDynamicBuildRequests += Packet->DrawCommandPacket.DynamicBuildRequests[PassIndex].Num();
				NumDynamicBuildFlags += Packet->DrawCommandPacket.DynamicBuildFlags[PassIndex].Num();
			}

			ViewCommands.MeshCommands[PassIndex].Reserve(NumVisibleCachedMeshDrawCommands);
			ViewCommands.DynamicMeshCommandBuildRequests[PassIndex].Reserve(NumDynamicBuildRequests);
			ViewCommands.DynamicMeshCommandBuildFlags[PassIndex].Reserve(NumDynamicBuildFlags);
			check(NumDynamicBuildRequests == NumDynamicBuildFlags);
		}

		View.DirtyIndirectLightingCacheBufferPrimitivesMutex.Lock();

		for (auto Packet : Packets)
		{
			Packet->Finalize();
			delete Packet;
		}

		View.DirtyIndirectLightingCacheBufferPrimitivesMutex.Unlock();

		Packets.Empty();

		// Finalize Nanite materials
		if (TaskData.bAddNaniteRelevance)
		{
			Nanite::FMaterialsSceneExtension& NaniteMaterials = Scene.GetExtension<Nanite::FMaterialsSceneExtension>();

			// This needs to complete before InitViews runs so that combined primitive/material relevance has been computed for Nanite
			NaniteMaterials.WaitForCacheMaterialBinsTask();

			FViewInfo& WriteView = View;
			{
				const FNaniteShadingPipelines& ShadingPipelines = NaniteMaterials.GetShadingPipelines(ENaniteMeshPass::BasePass);
				const FPrimitiveViewRelevance& CombinedRelevance = ShadingPipelines.CombinedRelevance;

				WriteView.ShadingModelMaskInView |= CombinedRelevance.ShadingModelMask;
				WriteView.bUsesGlobalDistanceField |= CombinedRelevance.bUsesGlobalDistanceField;
				WriteView.bUsesLightingChannels |= CombinedRelevance.bUsesLightingChannels;
				WriteView.bSceneHasSkyMaterial |= CombinedRelevance.bUsesSkyMaterial;
				WriteView.bHasDistortionPrimitives |= CombinedRelevance.bDistortion;
				WriteView.bHasCustomDepthPrimitives |= CombinedRelevance.bRenderCustomDepth;
				WriteView.bUsesCustomDepth |= (CombinedRelevance.CustomDepthStencilUsageMask & 1) > 0;
				WriteView.bUsesCustomStencil |= (CombinedRelevance.CustomDepthStencilUsageMask & (1 << 1)) > 0;
				WriteView.SubstrateViewData.MaxClosurePerPixel = FMath::Max(WriteView.SubstrateViewData.MaxClosurePerPixel, 8u - FMath::CountLeadingZeros8(CombinedRelevance.SubstrateClosureCountMask));
				WriteView.SubstrateViewData.MaxBytesPerPixel = FMath::Max(WriteView.SubstrateViewData.MaxBytesPerPixel, CombinedRelevance.SubstrateUintPerPixel * 4u);
				WriteView.SubstrateViewData.UsesTileTypeMask |= CombinedRelevance.SubstrateTileTypeMask;
				WriteView.SubstrateViewData.bUsesAnisotropy |= CombinedRelevance.bUsesAnisotropy;
			}
		}
	}

	TRACE_COUNTER_SET(Scene_Visibility_Relevance_NumPrimitivesProcessed, TaskData.TaskConfig.Relevance.NumPrimitivesProcessed);

	QUICK_SCOPE_CYCLE_COUNTER(STAT_ComputeAndMarkRelevanceForViewParallel_TransposeMeshBits);
	check(View.StaticMeshVisibilityMap.Num() == NumMeshes &&
		View.StaticMeshFadeOutDitheredLODMap.Num() == NumMeshes &&
		View.StaticMeshFadeInDitheredLODMap.Num() == NumMeshes
	);
	uint32* RESTRICT StaticMeshVisibilityMap_Words = View.StaticMeshVisibilityMap.GetData();
	uint32* RESTRICT StaticMeshFadeOutDitheredLODMap_Words = View.StaticMeshFadeOutDitheredLODMap.GetData();
	uint32* RESTRICT StaticMeshFadeInDitheredLODMap_Words = View.StaticMeshFadeInDitheredLODMap.GetData();
	const uint64* RESTRICT MarkMasks64 = (const uint64 * RESTRICT)MarkMasks;
	const uint8* RESTRICT MarkMasks8 = MarkMasks;
	for (uint32 BaseIndex = 0; BaseIndex < NumMeshes; BaseIndex += 32)
	{
		uint32 StaticMeshVisibilityMap_Word = 0;
		uint32 StaticMeshFadeOutDitheredLODMap_Word = 0;
		uint32 StaticMeshFadeInDitheredLODMap_Word = 0;
		uint32 Mask = 1;
		bool bAny = false;
		for (int32 QWordIndex = 0; QWordIndex < 4; QWordIndex++)
		{
			if (*MarkMasks64++)
			{
				for (int32 ByteIndex = 0; ByteIndex < 8; ByteIndex++, Mask <<= 1, MarkMasks8++)
				{
					uint8 MaskMask = *MarkMasks8;
					StaticMeshVisibilityMap_Word |= (MaskMask & EMarkMaskBits::StaticMeshVisibilityMapMask) ? Mask : 0;
					StaticMeshFadeOutDitheredLODMap_Word |= (MaskMask & EMarkMaskBits::StaticMeshFadeOutDitheredLODMapMask) ? Mask : 0;
					StaticMeshFadeInDitheredLODMap_Word |= (MaskMask & EMarkMaskBits::StaticMeshFadeInDitheredLODMapMask) ? Mask : 0;
				}
				bAny = true;
			}
			else
			{
				MarkMasks8 += 8;
				Mask <<= 8;
			}
		}
		if (bAny)
		{
			checkSlow(!*StaticMeshVisibilityMap_Words && !*StaticMeshFadeOutDitheredLODMap_Words && !*StaticMeshFadeInDitheredLODMap_Words);
			*StaticMeshVisibilityMap_Words = StaticMeshVisibilityMap_Word;
			*StaticMeshFadeOutDitheredLODMap_Words = StaticMeshFadeOutDitheredLODMap_Word;
			*StaticMeshFadeInDitheredLODMap_Words = StaticMeshFadeInDitheredLODMap_Word;
		}
		StaticMeshVisibilityMap_Words++;
		StaticMeshFadeOutDitheredLODMap_Words++;
		StaticMeshFadeInDitheredLODMap_Words++;
	}

	if (View.bIsSinglePassStereo)
	{
		check(View.StereoPass != EStereoscopicPass::eSSP_SECONDARY); // Secondary views should not calculate relevance
		if (const FViewInfo* SecondaryViewConst = View.GetInstancedView())
		{
			FViewInfo* SecondaryView = const_cast<FViewInfo*>(SecondaryViewConst);
			SecondaryView->PrimitiveVisibilityMap = View.PrimitiveVisibilityMap;
			SecondaryView->PrimitiveRayTracingVisibilityMap = View.PrimitiveRayTracingVisibilityMap;
			SecondaryView->PrimitiveDefinitelyUnoccludedMap = View.PrimitiveDefinitelyUnoccludedMap;
			SecondaryView->PrimitiveViewRelevanceMap = View.PrimitiveViewRelevanceMap;
			SecondaryView->StaticMeshVisibilityMap = View.StaticMeshVisibilityMap;
			SecondaryView->PrimitivesLODMask = View.PrimitivesLODMask;
			SecondaryView->NumVisibleDynamicPrimitives = View.NumVisibleDynamicPrimitives;
			SecondaryView->NumVisibleDynamicEditorPrimitives = View.NumVisibleDynamicEditorPrimitives;

			SecondaryView->ShadingModelMaskInView = View.ShadingModelMaskInView;
			SecondaryView->bUsesGlobalDistanceField = View.bUsesGlobalDistanceField;
			SecondaryView->bUsesLightingChannels = View.bUsesLightingChannels;
			SecondaryView->bTranslucentSurfaceLighting = View.bTranslucentSurfaceLighting;
			SecondaryView->bSceneHasSkyMaterial = View.bSceneHasSkyMaterial;
			SecondaryView->bHasSingleLayerWaterMaterial = View.bHasSingleLayerWaterMaterial;
			SecondaryView->bUsesSecondStageDepthPass = View.bUsesSecondStageDepthPass;
			SecondaryView->TranslucentPrimCount = View.TranslucentPrimCount;
			SecondaryView->bHasDistortionPrimitives = View.bHasDistortionPrimitives;
			SecondaryView->bHasCustomDepthPrimitives = View.bHasCustomDepthPrimitives;
			SecondaryView->CustomDepthStencilValues = View.CustomDepthStencilValues;
			SecondaryView->bUsesCustomDepth = View.bUsesCustomDepth;
			SecondaryView->bUsesCustomStencil = View.bUsesCustomStencil;
			SecondaryView->VolumetricMeshBatches = View.VolumetricMeshBatches;
			SecondaryView->SubstrateViewData.MaxClosurePerPixel = View.SubstrateViewData.MaxClosurePerPixel;
			SecondaryView->SubstrateViewData.MaxBytesPerPixel = View.SubstrateViewData.MaxBytesPerPixel;
			SecondaryView->SubstrateViewData.UsesTileTypeMask = View.SubstrateViewData.UsesTileTypeMask;
			SecondaryView->SubstrateViewData.bUsesAnisotropy = View.SubstrateViewData.bUsesAnisotropy;
		}
	}
}

///////////////////////////////////////////////////////////////////////////////

static void ComputeDynamicMeshRelevance(
	EShadingPath ShadingPath,
	bool bAddLightmapDensityCommands,
	bool bAddDebugViewModeCommands,
	bool bIsLumenTranslucencyRadianceCacheEnabled,
	bool bIsTLVUsingVoxelMarking,
	bool bIsFrontLayerTranslucencyEnabled,
	bool bSubmitsToUnculledPasses,
	const FPrimitiveViewRelevance& ViewRelevance,
	const FMeshBatchAndRelevance& MeshBatch,
	FViewInfo& View,
	FMeshPassMask& PassMask,
	FPrimitiveSceneInfo* PrimitiveSceneInfo,
	const FPrimitiveBounds& Bounds)
{
	const int32 NumElements = MeshBatch.Mesh->Elements.Num();
	const bool bIsTranslucentClippedDepthEnabled = NeedTSRTranslucentClippedDepthPass(View);
	// Filter out hair strands geometry, as custom depth is handled in a custom manner. This is only for hair strands, hair cards/meshes use the regular path. 
	// Use !bRenderInMainPass as a discriminant for filtering only hair strands geometry.
	const bool bIsCompatibleWithCustomDepth = !(ViewRelevance.bHairStrands && !ViewRelevance.bRenderInMainPass);

	if (ViewRelevance.bDrawRelevance && (ViewRelevance.bRenderInMainPass || ViewRelevance.bRenderCustomDepth || ViewRelevance.bRenderInDepthPass))
	{
		if (ViewRelevance.bRenderInSecondStageDepthPass && ShadingPath != EShadingPath::Mobile)
		{
			PassMask.Set(EMeshPass::SecondStageDepthPass);
			View.NumVisibleDynamicMeshElements[EMeshPass::SecondStageDepthPass] += NumElements;
		}
		else
		{
			PassMask.Set(EMeshPass::DepthPass);
			View.NumVisibleDynamicMeshElements[EMeshPass::DepthPass] += NumElements;
		}

		if (ViewRelevance.bRenderInMainPass || ViewRelevance.bRenderCustomDepth)
		{
			PassMask.Set(EMeshPass::BasePass);
			View.NumVisibleDynamicMeshElements[EMeshPass::BasePass] += NumElements;

			if (ViewRelevance.bUsesSkyMaterial)
			{
				PassMask.Set(EMeshPass::SkyPass);
				View.NumVisibleDynamicMeshElements[EMeshPass::SkyPass] += NumElements;
			}

			if (ViewRelevance.bUsesAnisotropy)
			{
				PassMask.Set(EMeshPass::AnisotropyPass);
				View.NumVisibleDynamicMeshElements[EMeshPass::AnisotropyPass] += NumElements;
			}

			if (ShadingPath == EShadingPath::Mobile)
			{
				PassMask.Set(EMeshPass::MobileBasePassCSM);
				View.NumVisibleDynamicMeshElements[EMeshPass::MobileBasePassCSM] += NumElements;
			}

			if (ViewRelevance.bRenderCustomDepth && bIsCompatibleWithCustomDepth)
			{
				PassMask.Set(EMeshPass::CustomDepth);
				View.NumVisibleDynamicMeshElements[EMeshPass::CustomDepth] += NumElements;
			}

			if (bAddLightmapDensityCommands)
			{
				PassMask.Set(EMeshPass::LightmapDensity);
				View.NumVisibleDynamicMeshElements[EMeshPass::LightmapDensity] += NumElements;
			}
#if !(UE_BUILD_SHIPPING || UE_BUILD_TEST)
			if (bAddDebugViewModeCommands)
			{
				PassMask.Set(EMeshPass::DebugViewMode);
				View.NumVisibleDynamicMeshElements[EMeshPass::DebugViewMode] += NumElements;
			}
#endif

#if WITH_EDITOR
			if (View.bAllowTranslucentPrimitivesInHitProxy)
			{
				PassMask.Set(EMeshPass::HitProxy);
				View.NumVisibleDynamicMeshElements[EMeshPass::HitProxy] += NumElements;
			}
			else
			{
				PassMask.Set(EMeshPass::HitProxyOpaqueOnly);
				View.NumVisibleDynamicMeshElements[EMeshPass::HitProxyOpaqueOnly] += NumElements;
			}
#endif

			if (ViewRelevance.bVelocityRelevance)
			{
				PassMask.Set(EMeshPass::Velocity);
				View.NumVisibleDynamicMeshElements[EMeshPass::Velocity] += NumElements;

				if (MeshBatch.PrimitiveSceneProxy->AnyMaterialUsesMotionVectorWorldOffset())
				{
					View.bUsesMotionVectorWorldOffset = true;
				}
			}

			if (ViewRelevance.bOutputsTranslucentVelocity)
			{
				PassMask.Set(EMeshPass::TranslucentVelocity);
				View.NumVisibleDynamicMeshElements[EMeshPass::TranslucentVelocity] += NumElements;
				const bool bAnyMaterialUsesTemporalResponsiveness = MeshBatch.PrimitiveSceneProxy->AnyMaterialUsesTemporalResponsiveness();
				if (ViewRelevance.bNormalTranslucency && bIsTranslucentClippedDepthEnabled && bAnyMaterialUsesTemporalResponsiveness)
				{
					PassMask.Set(EMeshPass::TranslucentVelocityClippedDepth);
					View.NumVisibleDynamicMeshElements[EMeshPass::TranslucentVelocityClippedDepth] += NumElements;
				}
			}

			if (ViewRelevance.bUsesSingleLayerWaterMaterial)
			{
				PassMask.Set(EMeshPass::SingleLayerWaterPass);
				View.NumVisibleDynamicMeshElements[EMeshPass::SingleLayerWaterPass] += NumElements;
				PassMask.Set(EMeshPass::SingleLayerWaterDepthPrepass);
				View.NumVisibleDynamicMeshElements[EMeshPass::SingleLayerWaterDepthPrepass] += NumElements;

				if (MeshBatch.PrimitiveSceneProxy->AnyMaterialUsesMotionVectorWorldOffset())
				{
					View.bSLWUsesMotionVectorWorldOffset = true;
				}
			}
		}
	}

	if (ViewRelevance.HasTranslucency()
		&& !ViewRelevance.bEditorPrimitiveRelevance
		&& ViewRelevance.bRenderInMainPass)
	{
		// Non-Nanite AVBOIT: the extinction splat, the exact front layer, and the opt-out list (AVBOIT::FAVBOITOptOutMeshBatch).
		const bool bIsAVBOITNonNaniteEnabled = AVBOIT::IsEnabled(View) && AVBOIT::IsNonNaniteTranslucencyEnabled();

		if (View.Family->AllowTranslucencyAfterDOF())
		{
			if ((ViewRelevance.bNormalTranslucency || (View.AutoBeforeDOFTranslucencyBoundary > 0.0f && ViewRelevance.bSeparateTranslucency)))
			{
				PassMask.Set(EMeshPass::TranslucencyStandard);
				View.NumVisibleDynamicMeshElements[EMeshPass::TranslucencyStandard] += NumElements;
			}

			if ((ViewRelevance.bNormalTranslucency || (View.AutoBeforeDOFTranslucencyBoundary > 0.0f && ViewRelevance.bSeparateTranslucency)) && ViewRelevance.bTranslucencyModulate && View.Family->AllowStandardTranslucencySeparated())
			{
				PassMask.Set(EMeshPass::TranslucencyStandardModulate);
				View.NumVisibleDynamicMeshElements[EMeshPass::TranslucencyStandardModulate] += NumElements;
			}

			if (ViewRelevance.bSeparateTranslucency)
			{
				PassMask.Set(EMeshPass::TranslucencyAfterDOF);
				View.NumVisibleDynamicMeshElements[EMeshPass::TranslucencyAfterDOF] += NumElements;
			}

			if (ViewRelevance.bSeparateTranslucency && ViewRelevance.bTranslucencyModulate)
			{
				PassMask.Set(EMeshPass::TranslucencyAfterDOFModulate);
				View.NumVisibleDynamicMeshElements[EMeshPass::TranslucencyAfterDOFModulate] += NumElements;
			}

			if (ViewRelevance.bPostMotionBlurTranslucency)
			{
				PassMask.Set(EMeshPass::TranslucencyAfterMotionBlur);
				View.NumVisibleDynamicMeshElements[EMeshPass::TranslucencyAfterMotionBlur] += NumElements;
			}
		}
		else
		{
			PassMask.Set(EMeshPass::TranslucencyAll);
			View.NumVisibleDynamicMeshElements[EMeshPass::TranslucencyAll] += NumElements;
		}

		{
			PassMask.Set(EMeshPass::TranslucencyHoldout);
			View.NumVisibleDynamicMeshElements[EMeshPass::TranslucencyHoldout] += NumElements;
		}

		if ((ViewRelevance.bTranslucentSurfaceLighting && bIsLumenTranslucencyRadianceCacheEnabled) || bIsTLVUsingVoxelMarking)
		{
			PassMask.Set(EMeshPass::LumenTranslucencyRadianceCacheMark);
			View.NumVisibleDynamicMeshElements[EMeshPass::LumenTranslucencyRadianceCacheMark] += NumElements;
		}

		if (ViewRelevance.bTranslucentSurfaceLighting && bIsFrontLayerTranslucencyEnabled)
		{
			PassMask.Set(EMeshPass::FrontLayerTranslucencyGBuffer);
			View.NumVisibleDynamicMeshElements[EMeshPass::FrontLayerTranslucencyGBuffer] += NumElements;
		}

		if (ViewRelevance.bDistortion)
		{
			PassMask.Set(EMeshPass::Distortion);
			View.NumVisibleDynamicMeshElements[EMeshPass::Distortion] += NumElements;
		}

		EMaterialOITWeights OITWeights;
		if (bIsAVBOITNonNaniteEnabled && AVBOIT::GetMeshBatchOITWeights(*MeshBatch.Mesh, View.FeatureLevel, OITWeights))
		{
			// Only meshes the splat processors keep: every dynamic element in a pass mask counts as a draw of that pass, which decides
			// whether the view builds a froxel volume (AVBOIT::InitViewResources).
			const FMaterial& Material = MeshBatch.Mesh->MaterialRenderProxy->GetIncompleteMaterialWithFallback(View.FeatureLevel);
			if (ShouldRenderInAVBOITExtinctionPass(MeshBatch.GetRenderInMainPass(), Material))
			{
				PassMask.Set(EMeshPass::AVBOITExtinction);
				View.NumVisibleDynamicMeshElements[EMeshPass::AVBOITExtinction] += NumElements;
			}

			if (AVBOIT::IsExactFrontLayerEnabled() && ShouldRenderInAVBOITFrontLayerPass(MeshBatch.GetRenderInMainPass(), Material))
			{
				PassMask.Set(EMeshPass::AVBOITFrontLayer);
				View.NumVisibleDynamicMeshElements[EMeshPass::AVBOITFrontLayer] += NumElements;
			}

			// Materials opting out of AVBOIT: drawn conventionally by a per-bucket pass built from this list. Depth weighted ones need
			// AVBOIT even in views with nothing to splat.
			if (OITWeights == EMaterialOITWeights::None)
			{
				View.AVBOIT.OptOutMeshBatches.Add({ MeshBatch.Mesh, MeshBatch.PrimitiveSceneProxy, INDEX_NONE });
			}
			View.AVBOIT.bHasDepthWeightedMeshes |= OITWeights == EMaterialOITWeights::Depth;
		}
	}

#if WITH_EDITOR
	if (ViewRelevance.bDrawRelevance)
	{
		PassMask.Set(EMeshPass::EditorSelection);
		View.NumVisibleDynamicMeshElements[EMeshPass::EditorSelection] += NumElements;

		PassMask.Set(EMeshPass::EditorLevelInstance);
		View.NumVisibleDynamicMeshElements[EMeshPass::EditorLevelInstance] += NumElements;
	}

	// Hair strands are not rendered into the base pass (bRenderInMainPass=0) and so this 
	// adds a special pass for allowing hair strands to be selectable.
	if (ViewRelevance.bHairStrands)
	{
		const EMeshPass::Type MeshPassType = View.bAllowTranslucentPrimitivesInHitProxy ? EMeshPass::HitProxy : EMeshPass::HitProxyOpaqueOnly;
		PassMask.Set(MeshPassType);
		View.NumVisibleDynamicMeshElements[MeshPassType] += NumElements;
	}
#endif

	if (bSubmitsToUnculledPasses && ViewRelevance.bHasVolumeMaterialDomain)
	{
		if (ShouldRenderMeshBatchWithHeterogeneousVolumes(MeshBatch.Mesh, MeshBatch.PrimitiveSceneProxy, View.FeatureLevel))
		{
			View.HeterogeneousVolumesMeshBatches.AddUninitialized(1);
			FVolumetricMeshBatch& BatchAndProxy = View.HeterogeneousVolumesMeshBatches.Last();
			BatchAndProxy.Mesh = MeshBatch.Mesh;
			BatchAndProxy.Proxy = MeshBatch.PrimitiveSceneProxy;
		}
		else
		{
			View.VolumetricMeshBatches.AddUninitialized(1);
			FVolumetricMeshBatch& BatchAndProxy = View.VolumetricMeshBatches.Last();
			BatchAndProxy.Mesh = MeshBatch.Mesh;
			BatchAndProxy.Proxy = MeshBatch.PrimitiveSceneProxy;
		}
	}

	if (bSubmitsToUnculledPasses && ViewRelevance.bUsesSkyMaterial)
	{
		View.SkyMeshBatches.AddUninitialized(1);
		FSkyMeshBatch& BatchAndProxy = View.SkyMeshBatches.Last();
		BatchAndProxy.Mesh = MeshBatch.Mesh;
		BatchAndProxy.Proxy = MeshBatch.PrimitiveSceneProxy;
		BatchAndProxy.bVisibleInMainPass = ViewRelevance.bRenderInMainPass;
		BatchAndProxy.bVisibleInRealTimeSkyCapture = PrimitiveSceneInfo->bVisibleInRealTimeSkyCapture;
	}

	if (bSubmitsToUnculledPasses && ViewRelevance.HasTranslucency() && PrimitiveSceneInfo->Proxy->SupportsSortedTriangles())
	{
		View.SortedTrianglesMeshBatches.AddUninitialized(1);
		FSortedTrianglesMeshBatch& BatchAndProxy = View.SortedTrianglesMeshBatches.Last();
		BatchAndProxy.Mesh = MeshBatch.Mesh;
		BatchAndProxy.Proxy = MeshBatch.PrimitiveSceneProxy;
	}

	if (ViewRelevance.bRenderInMainPass && ViewRelevance.bDecal)
	{
		// DecalRenderTargetModeMask could be cached in FMeshBatchAndRelevance as well
		const FMaterial& Material = MeshBatch.Mesh->MaterialRenderProxy->GetIncompleteMaterialWithFallback(View.FeatureLevel);
		uint8 DecalRenderTargetModeMask = DecalRendering::GetDecalRenderTargetModeMask(Material, View.FeatureLevel);
		for (uint8 DecalRenderTargetMode = 0; DecalRenderTargetMode < (uint8)EDecalRenderTargetMode::Num; ++DecalRenderTargetMode)
		{
			if (DecalRendering::IsCompatibleWithRenderTargetMode(DecalRenderTargetModeMask, (EDecalRenderTargetMode)DecalRenderTargetMode))
			{
				EMeshPass::Type DecalMeshPassType = DecalRendering::GetMeshPassType((EDecalRenderTargetMode)DecalRenderTargetMode);
				PassMask.Set(DecalMeshPassType);
				View.NumVisibleDynamicMeshElements[DecalMeshPassType] += NumElements;
			}
		}
	}

	const bool bIsHairStrandsCompatible = ViewRelevance.bHairStrands && IsHairStrandsEnabled(EHairStrandsShaderType::All, View.GetShaderPlatform());
	if (bIsHairStrandsCompatible)
	{
		// Disable bCheckLengthScaleInitialize when running hit proxy as LengthScale is not initialized
		const bool bCheckLengthScale = !View.Family->EngineShowFlags.As<FEditorShowFlags>().HitProxies;
		if (HairStrands::IsHairStrandsVF(MeshBatch.Mesh) && HairStrands::IsHairVisible(MeshBatch, bCheckLengthScale))
		{
			View.HairStrandsMeshElements.AddUninitialized(1);
			FMeshBatchAndRelevance& BatchAndProxy = View.HairStrandsMeshElements.Last();
			BatchAndProxy = MeshBatch;
		}

		if (HairStrands::IsHairCardsVF(MeshBatch.Mesh) && ViewRelevance.bRenderInMainPass)
		{
			View.HairCardsMeshElements.AddUninitialized(1);
			FMeshBatchAndRelevance& BatchAndProxy = View.HairCardsMeshElements.Last();
			BatchAndProxy = MeshBatch;
		}
	}
}

///////////////////////////////////////////////////////////////////////////////

/** 
 * Returns true if the scene has runtime virtual textures that hide primitives in the view. 
 * Must match FPrimitiveSceneProxy::IsShown(). 
*/
static bool DoRuntimeVirtualTexturesHidePrimitives(FScene const& Scene, FViewInfo const& View)
{
	if (View.bIsVirtualTexture)
	{
		return false;
	}

	uint8 bHideMaskEditor, bHideMaskGame;
	Scene.GetRuntimeVirtualTextureHidePrimitiveMask(bHideMaskEditor, bHideMaskGame);

#if WITH_EDITOR
	if (View.Family->EngineShowFlags.As<FEditorShowFlags>().Editor)
	{
		return bHideMaskEditor != 0 && !View.Family->EngineShowFlags.As<FDebugShowFlags>().VirtualTexturePrimitives;
	}
#endif
	return bHideMaskGame != 0;
}

FGPUOcclusionPacket::FGPUOcclusionPacket(FVisibilityViewPacket& InViewPacket, const FGPUOcclusionState& InOcclusionState)
	: ViewPacket(InViewPacket)
	, View(ViewPacket.View)
	, ViewState(*ViewPacket.ViewState)
	, OcclusionBoundsRecords(ViewPacket.OcclusionBoundsRecords)
	, OcclusionFeedback(ViewState.OcclusionFeedback)
	, PrimitiveOcclusionHistorySet(ViewState.Occlusion.PrimitiveOcclusionHistorySet)
	, HistoryElementIdCache(ViewState.Occlusion.HistoryElementIdCache)
	, Scene(ViewPacket.Scene)
#if WITH_EDITOR
	, EditorSceneData(Scene.GetExtensionPtr<FEditorSceneDataExtension>())
#endif
	, PrimitiveOcclusionFlags(Scene.PrimitiveData.OcclusionFlags.GetReadView())
	, PrimitiveSceneProxies(Scene.PrimitiveData.PrimitiveSceneProxies.GetReadView())
	, PrimitiveComponentIds(Scene.PrimitiveData.PrimitiveComponentIds.GetReadView())
	, PrimitiveCustomOcclusionBounds(Scene.PrimitiveData.CustomOcclusionBounds.GetReadView())
	, CustomOcclusionBoundsSlacks(Scene.PrimitiveData.CustomOcclusionBoundsSlacks.GetReadView())
	, PrimitiveBounds(Scene.PrimitiveData.PrimitiveBounds.GetReadView())
	, OcclusionState(InOcclusionState)
	, ViewOrigin(View.ViewMatrices.GetViewOrigin())
	, OcclusionFrameCounter(ViewState.OcclusionFrameCounter)
	, FeedbackVisibleTestPeriod(InOcclusionState.FeedbackVisibleTestPeriod)
	, PrimitiveProbablyVisibleTime(GEngine->PrimitiveProbablyVisibleTime)
	, CurrentRealTime(View.Family->Time.GetRealTimeSeconds())
	, NeverOcclusionTestDistanceSquared(GNeverOcclusionTestDistance* GNeverOcclusionTestDistance)
	, bUseOcclusionFeedback(View.FeatureLevel == ERHIFeatureLevel::ES3_1 && OcclusionFeedback.IsInitialized())
	, bHistoryIdCacheEnabled(InOcclusionState.bHistoryIdCacheEnabled)
	, bNewlyConsideredBBoxExpandActive(
		(GExpandNewlyOcclusionTestedBBoxesAmount > 0.0f || GExpandNewlyOcclusionTestedBBoxesScreenSpace > 0.0f) &&
		GFramesToExpandNewlyOcclusionTestedBBoxes > 0 && GFramesNotOcclusionTestedToExpandBBoxes > 0)
	, bRuntimeVirtualTexturesHidePrimitives(ViewPacket.bRuntimeVirtualTexturesHidePrimitives)
{}

template <bool bIsParallel, typename VisitorType>
bool FGPUOcclusionPacket::OcclusionCullPrimitive(VisitorType& Visitor, FOcclusionCullResult& Result, SceneData::FPrimitiveId Index)
{
	const uint8 OcclusionFlags = PrimitiveOcclusionFlags[Index];

	int32 NumSubQueries = 1;
	bool bSubQueries = false;
	const TArray<FBoxSphereBounds>* SubBounds = nullptr;
	int32 SubIsOccludedStart = 0;

	const auto SetAtomicBit = [] (FSceneRendererPrimitiveBitArray& Array, SceneData::FPrimitiveId Index, bool Value)
	{
		if constexpr (bIsParallel)
		{
			Array[Index].AtomicSet(Value);
		}
		else
		{
			Array[Index] = Value;
		}
	};

	if (OcclusionFlags & EOcclusionFlags::IsForceHidden)
	{
		// Primitive is not visible and does not need to be occlusion tested
		return false;
	}

	if ((OcclusionFlags & EOcclusionFlags::HasSubprimitiveQueries) && OcclusionState.bAllowSubQueries)
	{
		FPrimitiveSceneProxy* Proxy = PrimitiveSceneProxies[Index];
		SubBounds = Proxy->GetOcclusionQueries(&View);
		NumSubQueries = SubBounds->Num();
		bSubQueries = true;
		if (!NumSubQueries)
		{
			SetAtomicBit(View.PrimitiveVisibilityMap, Index, false);
			return false;
		}

		if (!SubIsOccluded || SubIsOccluded->Num() + NumSubQueries > SubIsOccluded->Max())
		{
			SubIsOccluded = View.Allocator.Create<TArray<bool>>();
			SubIsOccluded->Reserve(FMath::Max<uint32>(NumSubQueries, SubIsOccludedPageSize));
		}

		SubIsOccludedStart = SubIsOccluded->Num();
	}

	bool bIsVisible = true;
	bool bAllSubOcclusionStateIsDefinite = true;
	bool bAllSubOccluded = true;
	FPrimitiveComponentId PrimitiveId = PrimitiveComponentIds[Index];

	// Presolve for screen space bbox expansion
	FVector4 ExpansionWorldSpaceNewlyConsidered;
	FVector4 ExpansionWorldSpaceNotNewlyConsidered;
	FVector4 ViewProjectionHomogeneousVector;
	if (GExpandAllTestedBBoxesScreenSpace > 0.0f || GExpandNewlyOcclusionTestedBBoxesScreenSpace > 0.0f)
	{
		const FMatrix& InvViewProjectionMatrix = View.ViewMatrices.GetClipToWorld();

		float ExtentNewly = GExpandAllTestedBBoxesScreenSpace + GExpandNewlyOcclusionTestedBBoxesScreenSpace;
		FVector4 ExpansionScreenSpaceNewlyConsidered = FVector4(ExtentNewly / View.ViewRect.Width(), ExtentNewly / View.ViewRect.Height(), 0.0f, 0.0f);
		ExpansionWorldSpaceNewlyConsidered = InvViewProjectionMatrix.TransformFVector4(ExpansionScreenSpaceNewlyConsidered);

		float ExtentNotNewly = GExpandAllTestedBBoxesScreenSpace;
		FVector4 ExpansionScreenSpaceNotNewlyConsidered = FVector4(ExtentNotNewly / View.ViewRect.Width(), ExtentNotNewly / View.ViewRect.Height(), 0.0f, 0.0f);
		ExpansionWorldSpaceNotNewlyConsidered = InvViewProjectionMatrix.TransformFVector4(ExpansionScreenSpaceNotNewlyConsidered);

		const FMatrix& ViewProjectionMatrix = View.ViewMatrices.GetWorldToClip();
		ViewProjectionHomogeneousVector = FVector4(ViewProjectionMatrix.M[0][3], ViewProjectionMatrix.M[1][3], ViewProjectionMatrix.M[2][3], ViewProjectionMatrix.M[3][3]);
	}

	for (int32 SubQuery = 0; SubQuery < NumSubQueries; SubQuery++)
	{
		// Look up the primitive's occlusion history through the cached element id when possible.
		// Cached ids are hints: a hit is validated against the element's key, 
		// so stale ids (scene compaction, history trims, slot reuse) fallback to a find.
		FPrimitiveOcclusionHistory* PrimitiveOcclusionHistory = nullptr;
		const bool bUseHistoryIdCache = bHistoryIdCacheEnabled && !bSubQueries && HistoryElementIdCache.IsValidIndex(Index);
		if (bUseHistoryIdCache)
		{
			const FSetElementId CachedId = FSetElementId::FromInteger(HistoryElementIdCache[Index]);
			if (PrimitiveOcclusionHistorySet.IsValidId(CachedId))
			{
				FPrimitiveOcclusionHistory& Candidate = PrimitiveOcclusionHistorySet[CachedId];
				if (Candidate.PrimitiveId == PrimitiveId && Candidate.CustomIndex == SubQuery)
				{
					PrimitiveOcclusionHistory = &Candidate;
				}
			}
		}
		if (!PrimitiveOcclusionHistory)
		{
			const FSetElementId FoundId = PrimitiveOcclusionHistorySet.FindId(FPrimitiveOcclusionHistoryKey(PrimitiveId, SubQuery));
			if (FoundId.IsValidId())
			{
				PrimitiveOcclusionHistory = &PrimitiveOcclusionHistorySet[FoundId];
				if (bUseHistoryIdCache)
				{
					HistoryElementIdCache[Index] = FoundId.AsInteger();
				}
			}
		}

		bool bIsOccluded = false;
		bool bOcclusionStateIsDefinite = false;
		bool bThrottleFeedbackTest = false;

		if (!PrimitiveOcclusionHistory)
		{
			PrimitiveOcclusionHistory = Visitor.AddOcclusionHistory(FPrimitiveOcclusionHistory(PrimitiveId, SubQuery));
		}
		else
		{
			if (View.bIgnoreExistingQueries)
			{
				// If the view is ignoring occlusion queries, the primitive is definitely unoccluded.
				bOcclusionStateIsDefinite = View.bDisableQuerySubmissions;
			}
			else
			{
				if (bUseOcclusionFeedback)
				{
					// Validate if the snapshot holds a real result for this primitive.
					const uint32 SnapshotFrame = OcclusionFeedback.GetResultsFrameCounter();
					if (PrimitiveOcclusionHistory->PendingOcclusionQueryFrames[SnapshotFrame % FOcclusionQueryHelpers::MaxBufferedOcclusionFrames] == SnapshotFrame)
					{
						bIsOccluded = OcclusionFeedback.IsOccluded(FPrimitiveOcclusionHistoryKey(PrimitiveId, SubQuery));
						bOcclusionStateIsDefinite = true;
					}
					else if (!PrimitiveOcclusionHistory->WasOccludedLastFrame
						&& OcclusionFrameCounter - PrimitiveOcclusionHistory->LastTestFrameNumber <= uint32(FeedbackVisibleTestPeriod))
					{
						// No result in the snapshot (submission throttled, or readback not caught up yet with a recent test):
						// carry the previous visible verdict forward. Occluded verdicts are never carried forward,
						// so a missing result can never cull indefinitely.
						bIsOccluded = PrimitiveOcclusionHistory->WasOccludedLastFrame;
						bOcclusionStateIsDefinite = PrimitiveOcclusionHistory->OcclusionStateWasDefiniteLastFrame;
					}
					// Otherwise (new, returning, or not tested recently) treat as visible and indefinite, like a missing
					// query on the classic path, so components' LastRenderTime is not refreshed before a real result.

					// Only stably visible primitives are throttled (re-tested every N frames, staggered by
					// ComponentId, i.e. the local PrimitiveId); occluded ones are still tested every frame, so the
					// worst case is N-1 frames of extra drawing, never a late pop-in, regardless of mobility.
					if (FeedbackVisibleTestPeriod > 1
						&& !bIsOccluded
						&& bOcclusionStateIsDefinite
						&& PrimitiveOcclusionHistory->OcclusionStateWasDefiniteLastFrame
						&& !PrimitiveOcclusionHistory->WasOccludedLastFrame
						&& PrimitiveOcclusionHistory->BecameEligibleForQueryCooldown == 0
						&& (PrimitiveId.PrimIDValue + OcclusionFrameCounter) % uint32(FeedbackVisibleTestPeriod) != 0)
					{
						bThrottleFeedbackTest = true;
					}
				}
				else
				{
					// Read the occlusion query results.
					uint64 NumSamples = 0;
					bool bGrouped = false;
					FRHIRenderQuery* PastQuery = PrimitiveOcclusionHistory->GetQueryForReading(OcclusionFrameCounter, OcclusionState.NumBufferedFrames, OcclusionState.ReadBackLagTolerance, bGrouped);
					if (PastQuery)
					{
						if (RHIGetRenderQueryResult(PastQuery, NumSamples, true))
						{
							// we render occlusion without MSAA
							uint32 NumPixels = (uint32)NumSamples;

							// The primitive is occluded if none of its bounding box's pixels were visible in the previous frame's occlusion query.
							bIsOccluded = (NumPixels == 0);

							if (!bIsOccluded)
							{
								checkSlow(View.OneOverNumPossiblePixels > 0.0f);
								PrimitiveOcclusionHistory->LastPixelsPercentage = NumPixels * View.OneOverNumPossiblePixels;
							}
							else
							{
								PrimitiveOcclusionHistory->LastPixelsPercentage = 0.0f;
							}

							// Flag the primitive's occlusion state as definite if it wasn't grouped.
							bOcclusionStateIsDefinite = !bGrouped;
						}
						else
						{
							// If the occlusion query failed, treat the primitive as visible.  
							// already set bIsOccluded = false;
						}

						Result.NumTestedQueries++;
					}
					else
					{
						if (OcclusionState.NumBufferedFrames > 1 || GRHIMaximumInFlightQueries < MAX_int32)
						{
							// If there's no occlusion query for the primitive, assume it is whatever it was last frame
							bIsOccluded = PrimitiveOcclusionHistory->WasOccludedLastFrame;
							bOcclusionStateIsDefinite = PrimitiveOcclusionHistory->OcclusionStateWasDefiniteLastFrame;
						}
						else
						{
							// If there's no occlusion query for the primitive, set it's visibility state to whether it has been unoccluded recently.
							bIsOccluded = (PrimitiveOcclusionHistory->LastProvenVisibleTime + GEngine->PrimitiveProbablyVisibleTime < CurrentRealTime);
							// the state was definite last frame, otherwise we would have ran a query
							bOcclusionStateIsDefinite = true;
						}
						if (bIsOccluded)
						{
							PrimitiveOcclusionHistory->LastPixelsPercentage = 0.0f;
						}
						else
						{
							PrimitiveOcclusionHistory->LastPixelsPercentage = GEngine->MaxOcclusionPixelsFraction;
						}
					}
				}

				if (bIsOccluded && OcclusionBoundsRecords && OcclusionBoundsRecords->ShouldRecord(UE::Renderer::PrimitiveOcclusion::EBoundsRecordKind::Occluded))
				{
					const FBoxSphereBounds& Bounds = bSubQueries ? (*SubBounds)[SubQuery] 
						: (PrimitiveCustomOcclusionBounds.Contains(Index) ? PrimitiveCustomOcclusionBounds[Index] : PrimitiveBounds[Index].BoxSphereBounds);
					Visitor.AddOcclusionBoundsRecord({ Bounds.GetBox(), UE::Renderer::PrimitiveOcclusion::EBoundsRecordKind::Occluded, true });
				}
			}
		}

		// A throttled feedback test skips the submit block entirely (bounds load, distance math and batch entry).
		if (OcclusionState.bSubmitQueries && !bThrottleFeedbackTest)
		{
			bool bSkipNewlyConsidered = false;

			if (bNewlyConsideredBBoxExpandActive)
			{
				if (!PrimitiveOcclusionHistory->BecameEligibleForQueryCooldown && OcclusionFrameCounter - PrimitiveOcclusionHistory->LastConsideredFrameNumber > uint32(GFramesNotOcclusionTestedToExpandBBoxes))
				{
					PrimitiveOcclusionHistory->BecameEligibleForQueryCooldown = GFramesToExpandNewlyOcclusionTestedBBoxes;
				}

				bSkipNewlyConsidered = !!PrimitiveOcclusionHistory->BecameEligibleForQueryCooldown;

				if (bSkipNewlyConsidered)
				{
					PrimitiveOcclusionHistory->BecameEligibleForQueryCooldown--;
				}
			}

			const FBoxSphereBounds UnexpandedOcclusionBounds = bSubQueries ? (*SubBounds)[SubQuery] 
						: (PrimitiveCustomOcclusionBounds.Contains(Index) ? PrimitiveCustomOcclusionBounds[Index] : PrimitiveBounds[Index].BoxSphereBounds);
				

			const float Slop = OCCLUSION_SLOP + (CustomOcclusionBoundsSlacks.Contains(Index) ? CustomOcclusionBoundsSlacks[Index] : 0.0f);
			// scale occlusion bounds by GExpand*TestedBBoxesAmount in world space
			FBoxSphereBounds WorldSpaceExpandedOcclusionBounds = UnexpandedOcclusionBounds.ExpandBy(Slop);

			if (GExpandAllTestedBBoxesAmount > 0.0f || GExpandNewlyOcclusionTestedBBoxesAmount > 0.0f)
			{
				WorldSpaceExpandedOcclusionBounds = WorldSpaceExpandedOcclusionBounds.ExpandBy(GExpandAllTestedBBoxesAmount + (bSkipNewlyConsidered ? GExpandNewlyOcclusionTestedBBoxesAmount : 0.0));
			}
			
			// scale occlusion bounds by GExpand*TestedBBoxesScreenSpace in screen space
			FBoxSphereBounds FinalOcclusionBounds = WorldSpaceExpandedOcclusionBounds;
			if (GExpandAllTestedBBoxesScreenSpace > 0.0f || GExpandNewlyOcclusionTestedBBoxesScreenSpace > 0.0f)
			{
				FVector ExpansionWorldSpace = (bSkipNewlyConsidered) ? ExpansionWorldSpaceNewlyConsidered : ExpansionWorldSpaceNotNewlyConsidered;

				const float BoundsScreenSpace_W = FVector::DotProduct(FinalOcclusionBounds.Origin, ViewProjectionHomogeneousVector) + ViewProjectionHomogeneousVector.W;

				ExpansionWorldSpace *= BoundsScreenSpace_W;
				ExpansionWorldSpace = FVector(abs(ExpansionWorldSpace.X), abs(ExpansionWorldSpace.Y), abs(ExpansionWorldSpace.Z));

				FinalOcclusionBounds.BoxExtent = FinalOcclusionBounds.BoxExtent + ExpansionWorldSpace;
				FinalOcclusionBounds.SphereRadius = FinalOcclusionBounds.BoxExtent.Length();
			}

			const FBoxSphereBounds OcclusionBounds = FinalOcclusionBounds;

			// For PrimitiveOcclusion.Bounds: the bounds of a primitive whose occlusion is tested this frame.
			auto GetTestedBoundsRecords = [&]()
			{
				using UE::Renderer::PrimitiveOcclusion::EBoundsRecordKind;
				UE::Renderer::PrimitiveOcclusion::FTestedBoundsRecords Records;
				if (OcclusionBoundsRecords && OcclusionBoundsRecords->ShouldRecord(EBoundsRecordKind::QueriedUnexpanded))
				{
					Records.Add({ UnexpandedOcclusionBounds.GetBox(), EBoundsRecordKind::QueriedUnexpanded, bIsOccluded });
				}
				if (OcclusionBoundsRecords && OcclusionBoundsRecords->ShouldRecord(EBoundsRecordKind::QueriedExpanded))
				{
					Records.Add({ OcclusionBounds.GetBox(), EBoundsRecordKind::QueriedExpanded, bIsOccluded });
				}
				return Records;
			};
			auto RecordTestedBounds = [&]()
			{
				for (const UE::Renderer::PrimitiveOcclusion::FBoundsRecord& Record : GetTestedBoundsRecords())
				{
					Visitor.AddOcclusionBoundsRecord(Record);
				}
			};

			bool bAllowBoundsTest;
			if (FVector::DistSquared(ViewOrigin, OcclusionBounds.Origin) < NeverOcclusionTestDistanceSquared)
			{
				bAllowBoundsTest = false;
			}
			else if (View.bHasNearClippingPlane)
			{
				bAllowBoundsTest = View.NearClippingPlane.PlaneDot(OcclusionBounds.Origin) <
					-(FVector::BoxPushOut(View.NearClippingPlane, OcclusionBounds.BoxExtent));

			}
			else if (!View.IsPerspectiveProjection())
			{
				// Transform parallel near plane
				bAllowBoundsTest = View.WorldToScreen(OcclusionBounds.Origin).Z - View.ViewMatrices.GetViewToClip().M[2][2] * OcclusionBounds.SphereRadius < 1;
			}
			else
			{
				bAllowBoundsTest = OcclusionBounds.SphereRadius < HALF_WORLD_MAX;
			}

			if (bAllowBoundsTest)
			{
				PrimitiveOcclusionHistory->LastTestFrameNumber = OcclusionFrameCounter;

				if (bUseOcclusionFeedback)
				{
					// Stamp the submission frame for the verdict read above, and null the paired query pointer so
					// a later switch back to classic queries reads "tested, no result" instead of a stale query.
					const uint32 QueryFrameIndex = OcclusionFrameCounter % FOcclusionQueryHelpers::MaxBufferedOcclusionFrames;
					PrimitiveOcclusionHistory->PendingOcclusionQueryFrames[QueryFrameIndex] = OcclusionFrameCounter;
					PrimitiveOcclusionHistory->PendingOcclusionQuery[QueryFrameIndex] = nullptr;

					const FVector BoundOrigin = OcclusionBounds.Origin + View.ViewMatrices.GetPreViewTranslation();
					const FVector BoundExtent = OcclusionBounds.BoxExtent;

					Visitor.AddOcclusionFeedback(FOcclusionFeedbackEntry(FPrimitiveOcclusionHistoryKey(PrimitiveId, SubQuery), BoundOrigin, BoundExtent));
					RecordTestedBounds();
				}
				else
				{
					// decide if a query should be run this frame
					bool bRunQuery, bGroupedQuery;

					if (!bSubQueries && // sub queries are never grouped, we assume the custom code knows what it is doing and will group internally if it wants
						(OcclusionFlags & EOcclusionFlags::AllowApproximateOcclusion))
					{
						if (bIsOccluded)
						{
							// Primitives that were occluded the previous frame use grouped queries.
							bGroupedQuery = true;
							bRunQuery = true;
						}
						else if (bOcclusionStateIsDefinite)
						{
							bGroupedQuery = false;
							float Rnd = GOcclusionRandomStream.GetFraction();
							if (GRHISupportsExactOcclusionQueries)
							{
								float FractionMultiplier = FMath::Max(PrimitiveOcclusionHistory->LastPixelsPercentage / GEngine->MaxOcclusionPixelsFraction, 1.0f);
								bRunQuery = (FractionMultiplier * Rnd) < GEngine->MaxOcclusionPixelsFraction;
							}
							else
							{
								bRunQuery = CurrentRealTime - PrimitiveOcclusionHistory->LastProvenVisibleTime > PrimitiveProbablyVisibleTime * (0.5f * 0.25f * Rnd);
							}
						}
						else
						{
							bGroupedQuery = false;
							bRunQuery = true;
						}
					}
					else
					{
						// Primitives that need precise occlusion results use individual queries.
						bGroupedQuery = false;
						bRunQuery = true;
					}

					if (bRunQuery)
					{
						const FVector BoundOrigin = OcclusionBounds.Origin + View.ViewMatrices.GetPreViewTranslation();
						const FVector BoundExtent = OcclusionBounds.BoxExtent;

						if (GRHIMaximumInFlightQueries < MAX_int32 && !bGroupedQuery)
						{
							Visitor.AddThrottledOcclusionQuery(FThrottledOcclusionQuery(FPrimitiveOcclusionHistoryKey(PrimitiveId, SubQuery), BoundOrigin, BoundExtent, PrimitiveOcclusionHistory->LastQuerySubmitFrame()));
							if (OcclusionBoundsRecords)
							{
								Visitor.AddThrottledTestedBoundsRecords(GetTestedBoundsRecords());
							}
						}
						else
						{
							Visitor.AddOcclusionQuery(FOcclusionQuery(PrimitiveOcclusionHistory, BoundOrigin, BoundExtent, bGroupedQuery));
							RecordTestedBounds();
						}
					}
				}
			}
			else
			{
				// If the primitive's bounding box intersects the near clipping plane, treat it as definitely unoccluded.
				bIsOccluded = false;
				bOcclusionStateIsDefinite = true;
			}

			if (bIsOccluded && OcclusionBoundsRecords && OcclusionBoundsRecords->ShouldRecord(UE::Renderer::PrimitiveOcclusion::EBoundsRecordKind::OccludedExpanded))
			{
				Visitor.AddOcclusionBoundsRecord({ OcclusionBounds.GetBox(), UE::Renderer::PrimitiveOcclusion::EBoundsRecordKind::OccludedExpanded, true });
			}
		}

		// Set the primitive's considered time to keep its occlusion history from being trimmed.
		PrimitiveOcclusionHistory->LastConsideredTime = CurrentRealTime;
		if (!bIsOccluded && bOcclusionStateIsDefinite)
		{
			PrimitiveOcclusionHistory->LastProvenVisibleTime = CurrentRealTime;
		}

		PrimitiveOcclusionHistory->LastConsideredFrameNumber = OcclusionFrameCounter;
		PrimitiveOcclusionHistory->WasOccludedLastFrame = bIsOccluded;
		PrimitiveOcclusionHistory->OcclusionStateWasDefiniteLastFrame = bOcclusionStateIsDefinite;

		if (bSubQueries)
		{
			SubIsOccluded->Add(bIsOccluded);
			if (!bIsOccluded)
			{
				bAllSubOccluded = false;
			}
			if (bIsOccluded || !bOcclusionStateIsDefinite)
			{
				bAllSubOcclusionStateIsDefinite = false;
			}
		}
		else
		{
			if (bIsOccluded)
			{
				SetAtomicBit(View.PrimitiveVisibilityMap, Index, false);
				bIsVisible = false;
				Result.NumCulledPrimitives++;
			}
			else if (bOcclusionStateIsDefinite)
			{
				SetAtomicBit(View.PrimitiveDefinitelyUnoccludedMap, Index, true);
			}
		}
	}

	if (bSubQueries)
	{
		FPrimitiveSceneProxy* Proxy = PrimitiveSceneProxies[Index];
		Proxy->AcceptOcclusionResults(&View, SubIsOccluded, SubIsOccludedStart, SubIsOccluded->Num() - SubIsOccludedStart);

		if (bAllSubOccluded)
		{
			SetAtomicBit(View.PrimitiveVisibilityMap, Index, false);
			bIsVisible = false;
			Result.NumCulledPrimitives++;
		}
		else if (bAllSubOcclusionStateIsDefinite)
		{
			SetAtomicBit(View.PrimitiveDefinitelyUnoccludedMap, Index, true);
		}
	}

	return bIsVisible;
}

void FGPUOcclusionPacket::FProcessVisitor::AddOcclusionQuery(const FOcclusionQuery& Query)
{
	FRHIRenderQuery* RenderQuery = nullptr;

	if (Query.bGroupedQuery)
	{
		RenderQuery = Packet.View.GroupedOcclusionQueries.BatchPrimitive(Query.Bounds.Origin, Query.Bounds.Extent, DynamicVertexBuffer);
	}
	else
	{
		RenderQuery = Packet.View.IndividualOcclusionQueries.BatchPrimitive(Query.Bounds.Origin, Query.Bounds.Extent, DynamicVertexBuffer);
	}

	const uint32 QueryIndex = FOcclusionQueryHelpers::GetQueryIssueIndex(Packet.ViewState.OcclusionFrameCounter, Packet.OcclusionState.NumBufferedFrames);
	Packet.ViewState.Occlusion.LastOcclusionQueryArray[QueryIndex] = RenderQuery;
	Packet.ViewState.Occlusion.NumRequestedQueries++;

	Query.PrimitiveOcclusionHistory->SetCurrentQuery(
		Packet.ViewState.OcclusionFrameCounter,
		RenderQuery,
		Packet.OcclusionState.NumBufferedFrames,
		Query.bGroupedQuery,
		Packet.OcclusionState.bUseRoundRobinOcclusion
	);
}

void FGPUOcclusionPacket::FProcessVisitor::SubmitThrottledOcclusionQueries()
{
	if (ThrottledOcclusionQueries.IsEmpty())
	{
		return;
	}

	TArray<FThrottledOcclusionQuery*, SceneRenderingAllocator> SortedQueries;
	SortedQueries.Reserve(ThrottledOcclusionQueries.Num());

	for (FThrottledOcclusionQuery& ThrottledOcclusionQuery : ThrottledOcclusionQueries)
	{
		SortedQueries.Emplace(&ThrottledOcclusionQuery);
	}

	const int32 NumRequestedThrottledQueries = SortedQueries.Num();
	const int32 NumUsedQueries = Packet.View.GroupedOcclusionQueries.GetNumBatchOcclusionQueries();
	const int32 ThrottleThreshold = GRHIMaximumInFlightQueries / FMath::Min(Packet.OcclusionState.NumBufferedFrames, 2); // extra RHIT frame does not count

	int32 NumThrottledQueries = NumRequestedThrottledQueries;

	if (NumUsedQueries + NumRequestedThrottledQueries > ThrottleThreshold)
	{
		// We need to make progress, even if it means stalling and waiting for the GPU. At a minimum, we will do 10%.
		NumThrottledQueries = (NumRequestedThrottledQueries + 9) / 10;

		if (NumUsedQueries + NumThrottledQueries < ThrottleThreshold)
		{
			// We can do more than the minimum.
			NumThrottledQueries = ThrottleThreshold - NumUsedQueries;
		}
	}

	if (NumThrottledQueries < NumRequestedThrottledQueries)
	{
		SortedQueries.Sort([](const FThrottledOcclusionQuery& A, const FThrottledOcclusionQuery& B)
		{
			return A.LastQuerySubmitFrame < B.LastQuerySubmitFrame;
		});
	}

	for (int32 Index = 0; Index < NumThrottledQueries; ++Index)
	{
		FThrottledOcclusionQuery* Query = SortedQueries[Index];

		const int32 ThrottledQueryIndex = UE_PTRDIFF_TO_INT32(Query - ThrottledOcclusionQueries.GetData());
		if (ThrottledTestedBoundsRecords.IsValidIndex(ThrottledQueryIndex))
		{
			for (const UE::Renderer::PrimitiveOcclusion::FBoundsRecord& Record : ThrottledTestedBoundsRecords[ThrottledQueryIndex])
			{
				AddOcclusionBoundsRecord(Record);
			}
		}

		FPrimitiveOcclusionHistory* PrimitiveOcclusionHistory = PrimitiveOcclusionHistorySet.Find(Query->PrimitiveOcclusionHistoryKey);

		FRHIRenderQuery* RenderQuery = Packet.View.IndividualOcclusionQueries.BatchPrimitive(Query->Bounds.Origin, Query->Bounds.Extent, DynamicVertexBuffer);

		const uint32 QueryIndex = FOcclusionQueryHelpers::GetQueryIssueIndex(Packet.ViewState.OcclusionFrameCounter, Packet.OcclusionState.NumBufferedFrames);
		Packet.ViewState.Occlusion.LastOcclusionQueryArray[QueryIndex] = RenderQuery;
		Packet.ViewState.Occlusion.NumRequestedQueries++;

		PrimitiveOcclusionHistory->SetCurrentQuery(
			Packet.ViewState.OcclusionFrameCounter,
			RenderQuery,
			Packet.OcclusionState.NumBufferedFrames,
			false,
			Packet.OcclusionState.bUseRoundRobinOcclusion
		);
	}
}

///////////////////////////////////////////////////////////////////////////////

FGPUOcclusion::FGPUOcclusion(FVisibilityViewPacket& InViewPacket)
	: ViewPacket(InViewPacket)
	, Scene(ViewPacket.Scene)
	, View(ViewPacket.View)
	, ViewState(*ViewPacket.ViewState)
{
	// In single pass stereo we only submit queries from the primary view.
	State.bSubmitQueries = !View.bDisableQuerySubmissions && !(View.bIsSinglePassStereo && View.StereoPass == EStereoscopicPass::eSSP_SECONDARY);

#if !(UE_BUILD_SHIPPING || UE_BUILD_TEST)
	State.bSubmitQueries &= !ViewState.bIsFrozen;
#endif

	// Perform round-robin occlusion queries
	const bool bUseRoundRobinOcclusion = ViewState.IsRoundRobinEnabled() &&
		!View.bIsSinglePassStereo && // No round robin on single-pass stereo
		!View.bIsSceneCapture && // We only round-robin on the main renderer (not scene captures)
		IStereoRendering::IsStereoEyeView(View); // Only relevant to stereo views
	if (bUseRoundRobinOcclusion && !View.bIgnoreExistingQueries) // We do not alternate occlusion queries when we want to refresh the occlusion history
	{
		// For even frames, prevent left eye from occlusion querying
		// For odd frames, prevent right eye from occlusion querying
		const bool FrameParity = ((ViewState.PrevFrameNumber & 0x01) == 1);
		State.bSubmitQueries &= (FrameParity && IStereoRendering::IsAPrimaryView(View)) || (!FrameParity && IStereoRendering::IsASecondaryView(View));
	}

	State.bUseRoundRobinOcclusion = bUseRoundRobinOcclusion;

	State.NumBufferedFrames = FOcclusionQueryHelpers::GetNumBufferedFrames(Scene.GetFeatureLevel());
	State.ReadBackLagTolerance = State.NumBufferedFrames;

	State.bAllowSubQueries = GAllowSubPrimitiveQueries && !View.bDisableQuerySubmissions;

	if (State.bUseRoundRobinOcclusion)
	{
		// Round-robin occlusion culling involves reading frames that could be twice as stale as without round-robin
		State.ReadBackLagTolerance = State.NumBufferedFrames * 2;
	}

	// Occlusion CVars are sampled once per frame into the state and shared by the serial and parallel paths.
	State.FeedbackVisibleTestPeriod = FMath::Clamp(CVarOcclusionFeedbackVisibleTestPeriod.GetValueOnRenderThread(), 1, 8);
	State.bHistoryIdCacheEnabled = CVarOcclusionHistoryIdCache.GetValueOnRenderThread();

	TPrimitiveIdBasedArray<int32>& HistoryElementIdCache = ViewState.Occlusion.HistoryElementIdCache;
	if (State.bHistoryIdCacheEnabled)
	{
		HistoryElementIdCache.PadToNum(Scene.GetMaxPersistentPrimitiveIndex(), INDEX_NONE);
	}
	else if (!HistoryElementIdCache.IsEmpty())
	{
		HistoryElementIdCache.Empty();
	}
}

void FGPUOcclusion::Map(FRHICommandListImmediate& RHICmdListImmediate)
{
	SCOPED_NAMED_EVENT(MapOcclusionResults, FColor::Magenta);

	if (View.FeatureLevel == ERHIFeatureLevel::ES3_1 &&
		ViewState.OcclusionFeedback.IsInitialized())
	{
		QUICK_SCOPE_CYCLE_COUNTER(STAT_OcclusionFeedback_ReadbackResults);
		ViewState.OcclusionFeedback.ReadbackResults(RHICmdListImmediate);
		ViewState.OcclusionFeedback.AdvanceFrame(ViewState.OcclusionFrameCounter);
	}

	ViewState.PrimitiveOcclusionQueryPool.AdvanceFrame(
		ViewState.OcclusionFrameCounter,
		FOcclusionQueryHelpers::GetNumBufferedFrames(Scene.GetFeatureLevel()),
		State.bUseRoundRobinOcclusion);

	ViewState.Occlusion.NumRequestedQueries = 0;
}

void FGPUOcclusion::Unmap(FRHICommandListImmediate& RHICmdListImmediate)
{
	if (View.FeatureLevel == ERHIFeatureLevel::ES3_1)
	{
		// Initialize/release OcclusionFeedback system on demand
		if (GOcclusionFeedback_Enable == 0 && ViewState.OcclusionFeedback.IsInitialized())
		{
			ViewState.OcclusionFeedback.ReleaseResource();
		}
		else if (GOcclusionFeedback_Enable != 0 && !ViewState.OcclusionFeedback.IsInitialized())
		{
			ViewState.OcclusionFeedback.InitResource(RHICmdListImmediate);
		}
	}
}

void FGPUOcclusion::WaitForLastOcclusionQuery()
{
	const uint32 QueryIndex = FOcclusionQueryHelpers::GetQueryLookupIndex(ViewState.OcclusionFrameCounter, State.NumBufferedFrames);
	if (ViewState.Occlusion.LastOcclusionQueryArray[QueryIndex])
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(GPUBound_WaitingForGPUForOcclusionQueries_SeeGPUTrack);

		uint64 Result;
		const bool bWait = true;
		RHIGetRenderQueryResult(ViewState.Occlusion.LastOcclusionQueryArray[QueryIndex], Result, bWait);
		ViewState.Occlusion.LastOcclusionQueryArray[QueryIndex] = nullptr;
	}
}

///////////////////////////////////////////////////////////////////////////////

bool FGPUOcclusionParallelPacket::AddPrimitive(SceneData::FPrimitiveId ScenePrimitiveId)
{
	EOcclusionFlags::Type OcclusionFlags;

	if (CanBeOccluded(ScenePrimitiveId, OcclusionFlags))
	{
		Input.AddElement(ScenePrimitiveId);
		int32 NumSubQueries = 1;

		if (EnumHasAnyFlags(OcclusionFlags, EOcclusionFlags::HasSubprimitiveQueries) && OcclusionState.bAllowSubQueries)
		{
			NumSubQueries = PrimitiveSceneProxies[ScenePrimitiveId]->GetOcclusionQueries(&View)->Num();
		}

		NumInputSubQueries += NumSubQueries;
		return true;
	}

	View.PrimitiveDefinitelyUnoccludedMap[ScenePrimitiveId].AtomicSet(true);
	return false;
}

void FGPUOcclusionParallelPacket::LaunchOcclusionCullTask()
{
	check(!bTaskLaunched);

	if (Input.IsEmpty())
	{
		return;
	}

	bTaskLaunched = true;

	ViewPacket.Relevance.CommandPipe.AddNumCommands(1);

	FVisibilityTaskConfig& TaskConfig = ViewPacket.TaskConfig;

	Task = UE::Tasks::Launch(UE_SOURCE_LOCATION, [this, &TaskConfig]
	{
		FTaskTagScope Scope(ETaskTag::EParallelRenderingThread);

		FPrimitiveIndexList PrimitiveIndexList;
		const FOcclusionCullResult Result = OcclusionCullTask(PrimitiveIndexList);

		if (PrimitiveIndexList.IsEmpty())
		{
			ViewPacket.Relevance.CommandPipe.ReleaseNumCommands(1);
		}
		else
		{
			ViewPacket.Relevance.CommandPipe.EnqueueCommand(MoveTemp(PrimitiveIndexList));
		}

		RecordOcclusionCullResult(Result);

	}, TaskConfig.OcclusionCull.TaskPriority);
}

FOcclusionCullResult FGPUOcclusionParallelPacket::OcclusionCullTask(FPrimitiveIndexList& PrimitiveIndexList)
{
	SCOPED_NAMED_EVENT(OcclusionCull, FColor::Magenta);

	FOcclusionCullResult Result;

	PrimitiveIndexList.Reserve(Input.Num());

	for (SceneData::FPrimitiveId Index : Input)
	{
		if (OcclusionCullPrimitive<true>(RecordVisitor, Result, Index))
		{
			PrimitiveIndexList.Emplace(Index);
		}
	}

	return Result;
}

///////////////////////////////////////////////////////////////////////////////

void FGPUOcclusionParallel::AddPrimitives(FPrimitiveRange PrimitiveRange)
{
	WaitForLastOcclusionQuery();

	ForEachSetBitInChunks(View.PrimitiveVisibilityMap, PrimitiveRange.Chunks, [&](const FSceneRendererPrimitiveBitArray::FIterator& BitIt)
	{
		FGPUOcclusionParallelPacket* Packet = Packets.Last();

		if (Packet->AddPrimitive(BitIt.GetIndex()))
		{
			if (Packet->IsFull())
			{
				Packet->LaunchOcclusionCullTask();
				CreateOcclusionPacket();
			}
		}
		else
		{
			// The primitive will not be occluded, so accumulate a packet of primitives to send directly to the relevance pipe to reduce latency.
			NonOccludedPrimitives.Emplace(BitIt.GetIndex());

			if (NonOccludedPrimitives.Num() == MaxNonOccludedPrimitives)
			{
				ViewPacket.Relevance.CommandPipe.AddNumCommands(1);
				ViewPacket.Relevance.CommandPipe.EnqueueCommand(MoveTemp(NonOccludedPrimitives));
				NonOccludedPrimitives.Reset();
				NonOccludedPrimitives.Reserve(MaxNonOccludedPrimitives);
			}
		}
	});
}

void FGPUOcclusionParallel::Finish(UE::Tasks::FTaskEvent& OcclusionCullTasks)
{
	check(!bFinished);
	bFinished = true;

	Packets.Last()->LaunchOcclusionCullTask();

	if (!NonOccludedPrimitives.IsEmpty())
	{
		ViewPacket.Relevance.CommandPipe.AddNumCommands(1);
		ViewPacket.Relevance.CommandPipe.EnqueueCommand(MoveTemp(NonOccludedPrimitives));
		NonOccludedPrimitives.Reset();
	}

	for (FGPUOcclusionParallelPacket* Packet : Packets)
	{
		if (Packet->bTaskLaunched)
		{
			OcclusionCullTasks.AddPrerequisites(Packet->Task);
		}
	}

	OcclusionCullTasks.Trigger();
}

void FGPUOcclusionParallel::Finalize()
{
	check(bFinished);
	bFinalized = true;

	SCOPED_NAMED_EVENT(FinalizeOcclusionCull, FColor::Magenta);

	for (FGPUOcclusionParallelPacket* Packet : Packets)
	{
		FGPUOcclusionPacket::FProcessVisitor ProcessVisitor(*Packet, DynamicVertexBuffer);
		ProcessVisitor.Replay(Packet->RecordVisitor);
	}

	for (FGPUOcclusionParallelPacket* Packet : Packets)
	{
		// Wait to add occlusion histories until after replaying commands since it will invalidate pointers.
		for (FPrimitiveOcclusionHistory& OcclusionHistory : Packet->RecordVisitor.OcclusionHistories)
		{
			ViewState.Occlusion.PrimitiveOcclusionHistorySet.Add(OcclusionHistory);
		}

		delete Packet;
	}

	Packets.Empty();
	DynamicVertexBuffer.Commit();
	RHICmdList->FinishRecording();
	FinalizeTask.Trigger();
}

void FGPUOcclusionParallel::Map(FRHICommandListImmediate& RHICmdListImmediate)
{
	FGPUOcclusion::Map(RHICmdListImmediate);
	RHICmdList = new FRHICommandList(RHICmdListImmediate.GetGPUMask());
	RHICmdList->SwitchPipeline(ERHIPipeline::Graphics);
	DynamicVertexBuffer.Init(*RHICmdList);

	// Capture this before the cull tasks launch. They issue this frame's queries into the same slot.
	LastOcclusionQuery = ViewState.Occlusion.LastOcclusionQueryArray[FOcclusionQueryHelpers::GetQueryLookupIndex(ViewState.OcclusionFrameCounter, State.NumBufferedFrames)];
}

void FGPUOcclusionParallel::WaitForLastOcclusionQueryResults()
{
	if (LastOcclusionQuery)
	{
		// Exclude GPU waits from the RT critical path stat, like WaitOnRHIThreadFence (these waits simply get longer if the RT is running faster).
		UE::Stats::FThreadIdleStats::FScopeNonCriticalPath NonCriticalPathScope;
		TRACE_CPUPROFILER_EVENT_SCOPE(GPUBound_WaitingForGPUForOcclusionQueries_SeeGPUTrack);

		uint64 Result;
		const bool bWait = true;
		RHIGetRenderQueryResult(LastOcclusionQuery, Result, bWait);
		LastOcclusionQuery = nullptr;
	}
}

void FGPUOcclusionParallel::Unmap(FRHICommandListImmediate& RHICmdListImmediate)
{
	FinalizeTask.Wait();
	check(bFinalized);
	RHICmdListImmediate.QueueAsyncCommandListSubmit(RHICmdList);
	FGPUOcclusion::Unmap(RHICmdListImmediate);
}

///////////////////////////////////////////////////////////////////////////////

void FGPUOcclusionSerial::AddPrimitives(FPrimitiveRange PrimitiveRange)
{
	CSV_SCOPED_TIMING_STAT_EXCLUSIVE(FetchVisibilityForPrimitives);

	ForEachSetBitInChunks(View.PrimitiveVisibilityMap, PrimitiveRange.Chunks, [&](const FSceneRendererPrimitiveBitArray::FIterator& BitIt)
	{
		EOcclusionFlags::Type OcclusionFlags;
		if (Packet.CanBeOccluded(BitIt.GetIndex(), OcclusionFlags))
		{
			Packet.OcclusionCullPrimitive<false>(ProcessVisitor, OcclusionCullResult, BitIt.GetIndex());
		}
		else
		{
			View.PrimitiveDefinitelyUnoccludedMap.AccessCorrespondingBit(BitIt) = true;
		}
	});
}

void FGPUOcclusionSerial::Map(FRHICommandListImmediate& RHICmdListImmediate)
{
	FGPUOcclusion::Map(RHICmdListImmediate);
	DynamicVertexBuffer.Init(RHICmdListImmediate);
}

void FGPUOcclusionSerial::Unmap(FRHICommandListImmediate& RHICmdListImmediate)
{
	DynamicVertexBuffer.Commit();
	ProcessVisitor.SubmitThrottledOcclusionQueries();
	Packet.RecordOcclusionCullResult(OcclusionCullResult);
	FGPUOcclusion::Unmap(RHICmdListImmediate);
}

///////////////////////////////////////////////////////////////////////////////

static int32 PrecomputedOcclusionCull(FVisibilityViewPacket& ViewPacket, FPrimitiveRange PrimitiveRange)
{
	int32 NumOccludedPrimitives = 0;

	const FScene& Scene = ViewPacket.Scene;
	FViewInfo& View = ViewPacket.View;

	if (View.PrecomputedVisibilityData)
	{
		SCOPED_NAMED_EVENT(PrecomputedOcclusionCull, FColor::Magenta);
		QUICK_SCOPE_CYCLE_COUNTER(STAT_PrecomputedOcclusionCull);

		const auto OcclusionFlags = Scene.PrimitiveData.OcclusionFlags.GetReadView();
		const auto VisibilityIds = Scene.PrimitiveData.VisibilityIds.GetReadView();
		const auto CustomOcclusionBounds = Scene.PrimitiveData.CustomOcclusionBounds.GetReadView();
		const auto PrimitiveBounds = Scene.PrimitiveData.PrimitiveBounds.GetReadView();

		uint8 PrecomputedVisibilityFlags = EOcclusionFlags::CanBeOccluded | EOcclusionFlags::HasPrecomputedVisibility;

		ForEachSetBitInChunks(View.PrimitiveVisibilityMap, PrimitiveRange.Chunks, [&](const FSceneRendererPrimitiveBitArray::FIterator& BitIt)
		{
			const SceneData::FPrimitiveId ScenePrimitiveId = BitIt.GetIndex();

			if ((OcclusionFlags[ScenePrimitiveId] & PrecomputedVisibilityFlags) == PrecomputedVisibilityFlags)
			{
				FPrimitiveVisibilityId VisibilityId = VisibilityIds[ScenePrimitiveId];
				if ((View.PrecomputedVisibilityData[VisibilityId.ByteIndex] & VisibilityId.BitMask) == 0)
				{
					if (ViewPacket.OcclusionBoundsRecords && ViewPacket.OcclusionBoundsRecords->ShouldRecord(UE::Renderer::PrimitiveOcclusion::EBoundsRecordKind::PrecomputedOccluded))
					{
						const FBoxSphereBounds& Bounds = CustomOcclusionBounds.Contains(ScenePrimitiveId) ? CustomOcclusionBounds[ScenePrimitiveId] : PrimitiveBounds[ScenePrimitiveId].BoxSphereBounds;
						ViewPacket.OcclusionBoundsRecords->Records.Add({ Bounds.GetBox(), UE::Renderer::PrimitiveOcclusion::EBoundsRecordKind::PrecomputedOccluded, true });
					}

					View.PrimitiveVisibilityMap.AccessCorrespondingBit(BitIt) = false;
					INC_DWORD_STAT_BY(STAT_StaticallyOccludedPrimitives, 1);
					NumOccludedPrimitives++;
				}
			}
		});
	}

	return NumOccludedPrimitives;
}

///////////////////////////////////////////////////////////////////////////////

FVisibilityTaskConfig::FVisibilityTaskConfig(const FScene& Scene, TConstArrayView<FViewInfo*> Views, bool bRecordOcclusionBounds)
{
	Schedule = GVisibilityTaskSchedule != 0 ? EVisibilityTaskSchedule::Parallel : EVisibilityTaskSchedule::RenderThread;

	bUseVisibilityOctree = GFrustumCullUseOctree;

	if (Schedule == EVisibilityTaskSchedule::Parallel)
	{
		if (!FApp::ShouldUseThreadingForPerformance() || !GIsThreadedRendering || !GSupportsParallelOcclusionQueries || bRecordOcclusionBounds)
		{
			Schedule = EVisibilityTaskSchedule::RenderThread;
		}

#if !(UE_BUILD_SHIPPING || UE_BUILD_TEST)
		for (const FViewInfo* View : Views)
		{
			const FSceneViewState* ViewState = GetSceneViewState(*View);

			// Frozen matrices require modifying the view matrices which does not support the async path.
			if (ViewState && ViewState->bIsFrozen)
			{
				Schedule = EVisibilityTaskSchedule::RenderThread;
				break;
			}
		}
#endif
	}

	// Partition the persistent id domain into the chunks that go through culling and the chunks that hold
	// always-visible primitives. Always-visible primitives allocate under their own type ids, so chunks are
	// never mixed and the two task paths own disjoint chunk sets (and thus disjoint bit-array words).
	{
		const SceneData::FChunkBitMask& AlwaysVisibleBits = Scene.PrimitiveData.AlwaysVisible.GetStoredBits();
		const int32 NumIdChunks = Scene.GetMaxPersistentPrimitiveIndex() / SceneData::FIdAllocator::ChunkSize;
		const bool bSkipAlwaysVisible = Scene.ShouldSkipAlwaysVisible();

		TestedChunks.Reserve(NumIdChunks);

		for (int32 ChunkIndex = 0; ChunkIndex < NumIdChunks; ++ChunkIndex)
		{
			const uint64 AlwaysVisibleWord = bSkipAlwaysVisible ? AlwaysVisibleBits.GetChunkWord(ChunkIndex) : 0ULL;

			if (AlwaysVisibleWord != 0ULL)
			{
				checkSlow(AlwaysVisibleWord == Scene.PrimitiveData.GetAllocatedIdMask().GetChunkWord(ChunkIndex));
				AlwaysVisibleChunks.Add(ChunkIndex);
			}
			else
			{
				TestedChunks.Add(ChunkIndex);
			}
		}
	}

	NumTestedPrimitives = uint32(TestedChunks.Num() * SceneData::FIdAllocator::ChunkSize);
	NumVisiblePrimitives = uint32(AlwaysVisibleChunks.Num() * SceneData::FIdAllocator::ChunkSize);

	// Clear out the list of primitives if we are rendering timesliced shadows only.  This makes visibility and mesh command generation a NOP,
	// more or less.  Completely disabling the visibility task might be another option, but it requires still running light visibility (handled
	// by the visibility task), and several other downstream changes.  This approach of just not processing any primitives for visibility is
	// presumed to be simpler to maintain, and we could always do something more aggressive later.
	if (IsMobilePlatform(Scene.GetShaderPlatform()) && Views[0]->IsRuntimeReflectionCapture() && Scene.GetExtension<FReflectionEnvironmentSceneExtension>().ReflectionSceneData.RuntimeCaptureTimesliceFaceCount_RT == 0)
	{
		TestedChunks.Reset();
		AlwaysVisibleChunks.Reset();
		NumTestedPrimitives = 0;
		NumVisiblePrimitives = 0;
	}

	// note: The worker count can read zero while FScheduler::RestartWorkers is joining and restarting workers
	const uint32 NumWorkerThreads = FMath::Clamp(LowLevelTasks::FScheduler::Get().GetNumWorkers(), 1u, 16u);

	// These values tune the task granularity based on number of primitives in the scene and the number of worker tasks available.
	const uint32 NumAlwaysVisibleTasksPerThread = 2;
	const uint32 NumFrustumCullTasksPerThread   = 2;
	const uint32 NumOcclusionCullTasksPerThread = 2;
	const uint32 NumRelevanceTasksPerThread     = 32;

	const uint32 NumChunksPerTaskIfRenderThread = 64;

	// Always Visible
	{
		const uint32 NumChunks = uint32(AlwaysVisibleChunks.Num());

		if (Schedule == EVisibilityTaskSchedule::RenderThread)
		{
			AlwaysVisible.NumChunksPerTask = NumChunksPerTaskIfRenderThread;
		}
		else
		{
			AlwaysVisible.NumChunksPerTask = FMath::DivideAndRoundUp(NumChunks, NumWorkerThreads * NumAlwaysVisibleTasksPerThread);
		}

		AlwaysVisible.NumChunksPerTask = FMath::Max(AlwaysVisible.NumChunksPerTask, AlwaysVisible.MinChunksPerTask);
		AlwaysVisible.NumTasks = FMath::DivideAndRoundUp(NumChunks, AlwaysVisible.NumChunksPerTask);
	}

	// Frustum Cull
	{
		const uint32 NumChunks = uint32(TestedChunks.Num());

		if (GFrustumCullNumPrimitivesPerTask > 0)
		{
			FrustumCull.NumChunksPerTask = FMath::DivideAndRoundUp<uint32>(GFrustumCullNumPrimitivesPerTask, SceneData::FIdAllocator::ChunkSize);
		}
		else if (Schedule == EVisibilityTaskSchedule::RenderThread)
		{
			FrustumCull.NumChunksPerTask = NumChunksPerTaskIfRenderThread;
		}
		else
		{
			FrustumCull.NumChunksPerTask = FMath::DivideAndRoundUp(NumChunks, NumWorkerThreads * NumFrustumCullTasksPerThread);
		}

		FrustumCull.NumChunksPerTask = FMath::Max(FrustumCull.NumChunksPerTask, FrustumCull.MinChunksPerTask);
		FrustumCull.NumTasks = FMath::DivideAndRoundUp(NumChunks, FrustumCull.NumChunksPerTask);
	}

	// Occlusion Cull
	{
		OcclusionCull.Views.SetNum(Views.Num());

		for (int32 ViewIndex = 0; ViewIndex < Views.Num(); ++ViewIndex)
		{
			uint32& MaxQueriesPerTask = OcclusionCull.Views[ViewIndex].MaxQueriesPerTask;

			if (GOcclusionCullMaxQueriesPerTask > 0)
			{
				MaxQueriesPerTask = GOcclusionCullMaxQueriesPerTask;
			}
			else if (FSceneViewState* ViewState = GetSceneViewState(*Views[ViewIndex]))
			{
				MaxQueriesPerTask = FMath::DivideAndRoundUp(ViewState->Occlusion.NumRequestedQueries, NumWorkerThreads * NumOcclusionCullTasksPerThread);
			}

			MaxQueriesPerTask = FMath::Max(MaxQueriesPerTask, OcclusionCull.MinQueriesPerTask);
		}
	}

	// Relevance
	{
		const uint32 NumPrimitivesPerPacketIfRenderThread = 128;

		if (GRelevanceNumPrimitivesPerPacket > 0)
		{
			Relevance.NumPrimitivesPerPacket = GRelevanceNumPrimitivesPerPacket;
		}
		else if (Schedule == EVisibilityTaskSchedule::RenderThread)
		{
			Relevance.NumPrimitivesPerPacket = NumPrimitivesPerPacketIfRenderThread;
		}
		else
		{
			Relevance.NumPrimitivesPerPacket = FMath::DivideAndRoundUp(NumTestedPrimitives, NumWorkerThreads * NumRelevanceTasksPerThread);
		}

		Relevance.NumPrimitivesPerPacket = FMath::Clamp(Relevance.NumPrimitivesPerPacket, Relevance.MinPrimitivesPerTask, Relevance.MaxPrimitivesPerTask);
		Relevance.NumEstimatedPackets = FMath::DivideAndRoundUp(NumTestedPrimitives, Relevance.NumPrimitivesPerPacket);
	}
}

///////////////////////////////////////////////////////////////////////////////

FVisibilityViewPacket::FVisibilityViewPacket(FVisibilityTaskData& InTaskData, FScene& InScene, FViewInfo& InView, int32 InViewIndex)
	: TaskData(InTaskData)
	, TaskConfig(TaskData.TaskConfig)
	, Scene(InScene)
	, View(InView)
	, ViewState(GetSceneViewState(InView))
	, ViewIndex(InViewIndex)
	, OcclusionBoundsRecords(UE::Renderer::PrimitiveOcclusion::GetBoundsRecords(InTaskData.SceneRenderer, InView))
	, bRuntimeVirtualTexturesHidePrimitives(DoRuntimeVirtualTexturesHidePrimitives(Scene, View))
{
	if (ViewState && !View.Family->EngineShowFlags.As<FPrimitiveShowFlags>().Wireframe && DoOcclusionQueries(*View.Family))
	{
		if (TaskConfig.Schedule == EVisibilityTaskSchedule::Parallel)
		{
			OcclusionCull.ContextIfParallel = TaskData.Allocator.Create<FGPUOcclusionParallel>(*this);
		}
		else
		{
			OcclusionCull.ContextIfSerial = TaskData.Allocator.Create<FGPUOcclusionSerial>(*this);
		}
	}

	if (TaskConfig.Schedule == EVisibilityTaskSchedule::Parallel)
	{
		// Chain the frustum cull task to the relevance task since we only wait on relevance.
		Tasks.ComputeRelevance.AddPrerequisites(Tasks.FrustumCull);

		// Callback for when an occlusion command is queued from frustum culling.
		OcclusionCull.CommandPipe.SetCommandFunction([this](FPrimitiveRange PrimitiveRange)
		{
			UpdatePrimitiveFading(Scene, View, ViewState, PrimitiveRange);

			const int32 NumCulledPrimitives = PrecomputedOcclusionCull(*this, PrimitiveRange);

			if (OcclusionCull.ContextIfParallel)
			{
				OcclusionCull.ContextIfParallel->AddPrimitives(PrimitiveRange);
			}
			else
			{
				// When occlusion is disabled primitives are queued directly to the relevance context rather than as a command on the relevance pipe.
				ForEachSetBitInChunks(View.PrimitiveVisibilityMap, PrimitiveRange.Chunks, [this](const FSceneRendererPrimitiveBitArray::FIterator& BitIt)
				{
					Relevance.Context->AddPrimitive(BitIt.GetIndex());
				});
			}

			TaskConfig.OcclusionCull.NumCulledPrimitives.fetch_add(NumCulledPrimitives, std::memory_order_relaxed);
		});

		// Callback for when the occlusion pipe is done accepting commands.
		OcclusionCull.CommandPipe.SetEmptyFunction([this]
		{
			if (OcclusionCull.ContextIfParallel)
			{
				OcclusionCull.ContextIfParallel->Finish(Tasks.OcclusionCull);

				// Launch a follow-up task to finalize occlusion results after all occlusion packets have completed.
				UE::Tasks::Launch(UE_SOURCE_LOCATION, [this]
				{
					FTaskTagScope Scope(ETaskTag::EParallelRenderingThread);
					Relevance.CommandPipe.ReleaseNumCommands(1);
					OcclusionCull.ContextIfParallel->Finalize();

				}, Tasks.OcclusionCull, TaskConfig.OcclusionCull.FinalizeTaskPriority);
			}
			else
			{
				Relevance.CommandPipe.ReleaseNumCommands(1);
				Tasks.OcclusionCull.Trigger();
			}
		});

		// Take a reference on the occlusion command pipe that is released when all frustum cull commands are enqueued.
		OcclusionCull.CommandPipe.AddNumCommands(1);

		// Callback for when a relevance command is queued from occlusion.
		Relevance.CommandPipe.SetCommandFunction([this](FPrimitiveIndexList&& PrimitiveIndexList)
		{
			Relevance.Context->AddPrimitives(MoveTemp(PrimitiveIndexList));
		});

		// Callback for when the relevance pipe is done accepting commands.
		Relevance.CommandPipe.SetEmptyFunction([this]
		{
			Relevance.Context->Finish(Tasks.ComputeRelevance);

			// Only used in the ViewPackets.Num() == 1 case
			if (TaskData.DynamicMeshElements.CommandPipe)
			{
				TaskData.DynamicMeshElements.CommandPipe->ReleaseNumCommands(1);
			}
		});

		// Take a reference on the relevance command pipe that is released by the occlusion pipe when all occlusion commands are complete.
		Relevance.CommandPipe.AddNumCommands(1);
	}
}

void FVisibilityViewPacket::BeginInitVisibility()
{
	TRACE_CPUPROFILER_EVENT_SCOPE_TEXT(*FString::Printf(TEXT("BeginInitVisibility %d"), ViewIndex));

	// Mark all primitives as visible when not visibility culling
	bool bShouldVisibilityCull = GFrustumCullEnabled;

	UE::Tasks::FTaskEvent RelevancePrereqs{ UE_SOURCE_LOCATION };
	RelevancePrereqs.AddPrerequisites(Scene.GetCacheMeshDrawCommandsTask());

	// Offload initialization of maps that are not touched by frustum culling / occlusion until the relevance phase. These can be quite expensive to zero out.
	RelevancePrereqs.AddPrerequisites(UE::Tasks::Launch(UE_SOURCE_LOCATION, [this]
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(SceneVisibility_InitMaps);
		const int32 MaxStaticMeshIndex = Scene.GetExtension<FStaticMeshSceneExtension>().GetMaxStaticMeshIndex();
		View.DynamicMeshElementRanges.SetNumZeroed(Scene.GetMaxPersistentPrimitiveIndex());
		View.PrimitivesLODMask.Init(FLODMask(), Scene.GetMaxPersistentPrimitiveIndex());
		View.StaticMeshVisibilityMap.Init(false, MaxStaticMeshIndex);
		View.StaticMeshFadeOutDitheredLODMap.Init(false, MaxStaticMeshIndex);
		View.StaticMeshFadeInDitheredLODMap.Init(false, MaxStaticMeshIndex);

	}, TaskConfig.TaskPriority));

	// Allocate the view's visibility maps, sized to the persistent primitive id domain.
	const int32 MaxPersistentPrimitiveIndex = Scene.GetMaxPersistentPrimitiveIndex();
	View.PrimitiveVisibilityMap.Init(!bShouldVisibilityCull, MaxPersistentPrimitiveIndex);
	View.PrimitiveRayTracingVisibilityMap.Init(false, MaxPersistentPrimitiveIndex);
	View.PrimitiveDefinitelyUnoccludedMap.Init(!DoOcclusionQueries(*View.Family), MaxPersistentPrimitiveIndex);
	View.PotentiallyFadingPrimitiveMap.Init(false, MaxPersistentPrimitiveIndex);
	View.PrimitiveFadeUniformBuffers.SetNumZeroed(MaxPersistentPrimitiveIndex);
	View.PrimitiveFadeUniformBufferMap.Init(false, MaxPersistentPrimitiveIndex);
	View.PrimitiveViewRelevanceMap.Reset(MaxPersistentPrimitiveIndex);
	View.PrimitiveViewRelevanceMap.AddZeroed(MaxPersistentPrimitiveIndex);

	RelevancePrereqs.Trigger();

	if (View.ShowOnlyPrimitives.IsSet())
	{
		View.bHasNoVisiblePrimitive = View.ShowOnlyPrimitives->Num() == 0;
	}

	Relevance.Context = TaskData.Allocator.Create<FComputeAndMarkRelevance>(TaskData, Scene, View, ViewIndex, RelevancePrereqs);

	ClearStalePrimitiveFadingStates(View, ViewState);

	// Development builds sometimes override frustum culling, e.g. dependent views in the editor.
#if !(UE_BUILD_SHIPPING || UE_BUILD_TEST)
	if (ViewState)
	{
		// For views with frozen visibility, check if the primitive is in the frozen visibility set.
		if (ViewState->bIsFrozen)
		{
			bShouldVisibilityCull = false;
			for (FPrimitiveSceneInfo* PrimitiveSceneInfo : Scene.PrimitiveData.SceneInfos.GetReadView())
			{
				if (ViewState->FrozenPrimitives.Contains(PrimitiveSceneInfo->PrimitiveComponentId))
				{
					View.PrimitiveVisibilityMap[PrimitiveSceneInfo->GetSceneDataId()] = true;
				}
			}
		}
	}
#endif

	const float MaxDrawDistanceScale = GetCachedScalabilityCVars().ViewDistanceScale * GetCachedScalabilityCVars().CalculateFieldOfViewDistanceScale(View.DesiredFOV);
	const FHLODVisibilityState* HLODState = nullptr;

	// Most views use standard frustum culling.
	if (bShouldVisibilityCull)
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(HLODInit);

		// Update HLOD transition/visibility states to allow use during distance culling
		FLODHierarchySceneExtensionRenderer& LODHierarchy = TaskData.SceneRenderer.GetSceneExtensionRenderer<FLODHierarchySceneExtensionRenderer>();

		if (LODHierarchy.IsActive())
		{
			LODHierarchy.UpdateVisibilityStates(View, ViewIndex);

			if (ViewState)
			{
				HLODState = &ViewState->HLODVisibilityState;
			}
		}
		else
		{
			LODHierarchy.ClearVisibilityState(View);
		}
	}

	Tasks.LightVisibility.Trigger();

	FFrustumCullingFlags Flags;
	Flags.bShouldVisibilityCull  = bShouldVisibilityCull;
	Flags.bUseCustomCulling      = View.CustomVisibilityQuery && View.CustomVisibilityQuery->Prepare();
	Flags.bUseSphereTestFirst    = GFrustumCullUseSphereTestFirst;
	Flags.bUseFastIntersect      = (View.GetCullingFrustum().PermutedPlanes.Num() == 8) && GFrustumCullUseFastIntersect;
	Flags.bUseVisibilityOctree   = TaskConfig.bUseVisibilityOctree;
	Flags.bHasHiddenPrimitives   = View.HiddenPrimitives.Num() > 0;
	Flags.bHasShowOnlyPrimitives = View.ShowOnlyPrimitives.IsSet();

	// Build persistent-indexed bit arrays from the TSet containers so IsPrimitiveHidden is a single bit test.
	if (Flags.bHasHiddenPrimitives)
	{
		View.HiddenPrimitivesMap.Init(false, Scene.GetMaxPersistentPrimitiveIndex());
		for (const FPrimitiveComponentId& ComponentId : View.HiddenPrimitives)
		{
			FPrimitiveSceneInfo* const* InfoPtr = Scene.PrimitiveComponentIdToInfoMap.Find(ComponentId);
			if (InfoPtr && *InfoPtr)
			{
				View.HiddenPrimitivesMap[(*InfoPtr)->GetSceneDataId()] = true;
			}
		}
	}

	if (Flags.bHasShowOnlyPrimitives)
	{
		View.ShowOnlyPrimitivesMap.Init(false, Scene.GetMaxPersistentPrimitiveIndex());
		for (const FPrimitiveComponentId& ComponentId : *View.ShowOnlyPrimitives)
		{
			FPrimitiveSceneInfo* const* InfoPtr = Scene.PrimitiveComponentIdToInfoMap.Find(ComponentId);
			if (InfoPtr && *InfoPtr)
			{
				View.ShowOnlyPrimitivesMap[(*InfoPtr)->GetSceneDataId()] = true;
			}
		}
	}

	UE::Tasks::FTask PrerequisiteTask;

#if RHI_RAYTRACING
	View.RayTracingCullingParameters.Init(View);

	// Sync cached raytracing tasks ShouldCullForRayTracing.
	PrerequisiteTask = Scene.GetCacheRayTracingPrimitivesTask();
#endif

	FSceneBitArray* VisibleNodes = nullptr;

	if (bShouldVisibilityCull && Flags.bUseVisibilityOctree)
	{
		VisibleNodes = TaskData.Allocator.Create<FSceneBitArray>();
		const FConvexVolume& ViewCullingFrustum = View.GetCullingFrustum();
		CullOctree(Scene, View, Flags, *VisibleNodes, ViewCullingFrustum);
	}

	const bool bCullingIsThreadsafe = (!Flags.bUseCustomCulling || View.CustomVisibilityQuery->IsThreadsafe());

	if (TaskConfig.Schedule == EVisibilityTaskSchedule::Parallel)
	{
		// Always Visible. These tasks own chunks (and thus bit-array words) disjoint from the frustum cull
		// tasks, so no ordering between the two is required; completion is folded into the frustum cull event.
		if (TaskConfig.AlwaysVisible.NumTasks > 0)
		{
			for (uint32 TaskIndex = 0; TaskIndex < TaskConfig.AlwaysVisible.NumTasks; ++TaskIndex)
			{
				Tasks.AlwaysVisible.AddPrerequisites(
					UE::Tasks::Launch(UE_SOURCE_LOCATION, [this, Flags, TaskIndex, AccessHandle = SceneData::CaptureTaskAccess()]
				{
					TRACE_CPUPROFILER_EVENT_SCOPE(SceneVisibility_AlwaysVisible);
					FTaskTagScope TaskTagScope(ETaskTag::EParallelRenderingThread);
					SceneData::FTaskAccessScope AccessScope(AccessHandle);
					UpdateAlwaysVisible(Scene, View, Flags, TaskConfig.GetAlwaysVisibleChunkSlice(TaskIndex));

				}, PrerequisiteTask, TaskConfig.AlwaysVisible.TaskPriority, UE::Tasks::EExtendedTaskPriority::None));
			}

			Tasks.FrustumCull.AddPrerequisites(Tasks.AlwaysVisible);
		}

		// Frustum Cull
		{
			// Frustum culling tasks have to run serially if custom culling is not thread-safe.
			const UE::Tasks::EExtendedTaskPriority ExtendedTaskPriority = GetExtendedTaskPriority(bCullingIsThreadsafe);

			// Assign the number of expected commands first so the pipe can determine when the last task has completed.
			OcclusionCull.CommandPipe.AddNumCommands(TaskConfig.FrustumCull.NumTasks);

			for (uint32 TaskIndex = 0; TaskIndex < TaskConfig.FrustumCull.NumTasks; ++TaskIndex)
			{
				Tasks.FrustumCull.AddPrerequisites(
					UE::Tasks::Launch(UE_SOURCE_LOCATION, [this, Flags, MaxDrawDistanceScale, HLODState, VisibleNodes, TaskIndex, AccessHandle = SceneData::CaptureTaskAccess()]() mutable
				{
					TRACE_CPUPROFILER_EVENT_SCOPE(SceneVisibility_FrustumCull);
					FTaskTagScope TaskTagScope(ETaskTag::EParallelRenderingThread);
					SceneData::FTaskAccessScope AccessScope(AccessHandle);

					FPrimitiveRange PrimitiveRange;
					PrimitiveRange.Chunks = TaskConfig.GetTestedChunkSlice(TaskIndex);

					int32 NumCulledPrimitives = FrustumCull(Scene, View, Flags, MaxDrawDistanceScale, HLODState, VisibleNodes, PrimitiveRange.Chunks);

					// Skip rendering of dynamic objects without static lighting for static reflection captures.
					if (View.bStaticSceneOnly)
					{
						const auto PrimitiveSceneProxies = Scene.PrimitiveData.PrimitiveSceneProxies.GetReadView();

						ForEachSetBitInChunks(View.PrimitiveVisibilityMap, PrimitiveRange.Chunks, [&](const FSceneRendererPrimitiveBitArray::FIterator& BitIt)
						{
							// Projected decals have no static lighting, they keep drawing onto the static scene.
							FPrimitiveSceneProxy const* Proxy = PrimitiveSceneProxies[BitIt.GetIndex()];
							if (!Proxy->HasStaticLighting() && !Proxy->IsProjectedDecal())
							{
								View.PrimitiveVisibilityMap.AccessCorrespondingBit(BitIt) = false;
								NumCulledPrimitives++;
							}
						});
					}

					// Skip rendering of small objects when in wireframe mode for performance since wireframe doesn't enable occlusion culling.
					if (View.Family->EngineShowFlags.As<FPrimitiveShowFlags>().Wireframe)
					{
						const float ScreenSizeScale = FMath::Max(View.ViewMatrices.GetViewToClip().M[0][0] * View.ViewRect.Width(), View.ViewMatrices.GetViewToClip().M[1][1] * View.ViewRect.Height());
						const auto PrimitiveBounds = Scene.PrimitiveData.PrimitiveBounds.GetReadView();

						ForEachSetBitInChunks(View.PrimitiveVisibilityMap, PrimitiveRange.Chunks, [&](const FSceneRendererPrimitiveBitArray::FIterator& BitIt)
						{
							if (ScreenSizeScale * PrimitiveBounds[BitIt.GetIndex()].BoxSphereBounds.SphereRadius <= GWireframeCullThreshold)
							{
								View.PrimitiveVisibilityMap.AccessCorrespondingBit(BitIt) = false;
								NumCulledPrimitives++;
							}
						});
					}

					const int32 NumVisiblePrimitives = PrimitiveRange.GetMaxNumPrimitives() - NumCulledPrimitives;

					if (NumVisiblePrimitives == 0)
					{
						OcclusionCull.CommandPipe.ReleaseNumCommands(1);
					}
					else
					{
						OcclusionCull.CommandPipe.EnqueueCommand(PrimitiveRange);
					}

					TaskConfig.FrustumCull.NumCulledPrimitives.fetch_add(NumCulledPrimitives, std::memory_order_relaxed);

				}, PrerequisiteTask, TaskConfig.TaskPriority, ExtendedTaskPriority));
			}

			OcclusionCull.CommandPipe.ReleaseNumCommands(1);
		}
	}
	else
	{
		const bool bSingleThreaded = !FApp::ShouldUseThreadingForPerformance() || !bCullingIsThreadsafe;

		PrerequisiteTask.Wait();

		ParallelFor(TaskConfig.AlwaysVisible.NumTasks, [this, Flags](int32 TaskIndex)
		{
			TRACE_CPUPROFILER_EVENT_SCOPE(SceneVisibility_AlwaysVisible);
			FTaskTagScope TaskTagScope(ETaskTag::EParallelRenderingThread);
			UpdateAlwaysVisible(Scene, View, Flags, TaskConfig.GetAlwaysVisibleChunkSlice(TaskIndex));

		}, bSingleThreaded);

		ParallelFor(TaskConfig.FrustumCull.NumTasks, [this, Flags, MaxDrawDistanceScale, HLODState, VisibleNodes](int32 TaskIndex)
		{
			TRACE_CPUPROFILER_EVENT_SCOPE(SceneVisibility_FrustumCull);
			FTaskTagScope TaskTagScope(ETaskTag::EParallelRenderingThread);
			int32 NumCulledPrimitives = FrustumCull(Scene, View, Flags, MaxDrawDistanceScale, HLODState, VisibleNodes, TaskConfig.GetTestedChunkSlice(TaskIndex));
			TaskConfig.FrustumCull.NumCulledPrimitives.fetch_add(NumCulledPrimitives, std::memory_order_relaxed);

		}, bSingleThreaded);
	}

	Tasks.AlwaysVisible.Trigger();
	Tasks.FrustumCull.Trigger();
}

///////////////////////////////////////////////////////////////////////////////

FDynamicMeshElementContext::FDynamicMeshElementContext(FSceneRenderer& SceneRenderer)
	: FirstViewFamily(SceneRenderer.ViewFamily)
	, Views(SceneRenderer.AllViews)
	, PrimitiveSceneInfos(SceneRenderer.Scene->PrimitiveData.SceneInfos.GetReadView())
	// Defer committing GPU scene and Material updates until the mesh collectors are finished. Deferring materials allows VT updates to
	// overlap with GDME (uniform expression updates can't happen at the same time as the async VT system update), and since we are going
	// wide across a single view we would otherwise have to lock for GPU scene updates.
	, MeshCollector(SceneRenderer.FeatureLevel, SceneRenderer.Allocator, FMeshElementCollector::ECommitFlags::DeferAll)
#if WITH_EDITOR
	, EditorMeshCollector(SceneRenderer.FeatureLevel, SceneRenderer.Allocator, FMeshElementCollector::ECommitFlags::DeferAll)
#endif
	, RHICmdList(new FRHICommandList(FRHIGPUMask::All()))
	, DynamicVertexBuffer(*RHICmdList)
	, DynamicIndexBuffer(*RHICmdList)
{
	// With Custom Render Passes, it's possible to have Views that point to a different Family.  Divide Views into groups with the same family.
	uint8 ViewSubsetMask = 0;
	int32 LastViewIndex = Views.Num() - 1;
	for (int32 ViewIndex = 0; ViewIndex <= LastViewIndex; ViewIndex++)
	{
		ViewSubsetMask |= 1u << ViewIndex;

		// Check if the next element has a different ViewFamily, or this is the last view.  If so, emit the GetDynamicMeshElements call
		// with visibility mask bits set for the subset of views with the same ViewFamily, and reset the mask for the next family.
		if (ViewIndex == LastViewIndex || Views[ViewIndex]->Family != Views[ViewIndex + 1]->Family)
		{
			// Emit a batch with the given mask, and reset the mask
			ViewFamilyGroups.Add({ Views[ViewIndex]->Family, ViewSubsetMask });
			ViewSubsetMask = 0;
		}
	}

	RHICmdList->SwitchPipeline(ERHIPipeline::Graphics);

	ViewMeshArraysPerView.SetNum(Views.Num());

	MeshCollector.Start(
		*RHICmdList,
		DynamicVertexBuffer,
		DynamicIndexBuffer,
		SceneRenderer.DynamicReadBufferForInitViews
	);

	for (int32 ViewIndex = 0; ViewIndex < Views.Num(); ViewIndex++)
	{
		FViewInfo& View = *Views[ViewIndex];
		FViewMeshArrays& ViewMeshArrays = ViewMeshArraysPerView[ViewIndex];

		MeshCollector.AddViewMeshArrays(
			&View,
			&ViewMeshArrays.DynamicMeshElements,
			&ViewMeshArrays.SimpleElementCollector,
			&View.DynamicPrimitiveCollector
#if UE_ENABLE_DEBUG_DRAWING
			, &ViewMeshArrays.DebugSimpleElementCollector
#endif
		);
	}

#if WITH_EDITOR
	if (GIsEditor)
	{
		EditorMeshCollector.Start(
			*RHICmdList,
			DynamicVertexBuffer,
			DynamicIndexBuffer,
			SceneRenderer.DynamicReadBufferForInitViews
		);

		for (int32 ViewIndex = 0; ViewIndex < Views.Num(); ViewIndex++)
		{
			FViewInfo& View = *Views[ViewIndex];
			FViewMeshArrays& ViewMeshArrays = ViewMeshArraysPerView[ViewIndex];

			EditorMeshCollector.AddViewMeshArrays(
				&View,
				&ViewMeshArrays.DynamicEditorMeshElements,
				&ViewMeshArrays.EditorSimpleElementCollector,
				&View.DynamicPrimitiveCollector
#if UE_ENABLE_DEBUG_DRAWING
				, &ViewMeshArrays.DebugSimpleElementCollector
#endif
			);
		}
	}
#endif
}

FGraphEventRef FDynamicMeshElementContext::LaunchRenderThreadTask(FDynamicPrimitiveIndexList&& PrimitiveIndexList)
{
	return FFunctionGraphTask::CreateAndDispatchWhenReady([this, PrimitiveIndexList = MoveTemp(PrimitiveIndexList)]
	{
		SCOPED_NAMED_EVENT(GatherDynamicMeshElements, FColor::Magenta);

		for (FDynamicPrimitiveIndex PrimitiveIndex : PrimitiveIndexList.Primitives)
		{
			GatherDynamicMeshElementsForPrimitive(PrimitiveSceneInfos[SceneData::FPrimitiveId { (int32)PrimitiveIndex.Index }], PrimitiveIndex.ViewMask);
		}

#if WITH_EDITOR
		for (FDynamicPrimitiveIndex PrimitiveIndex : PrimitiveIndexList.EditorPrimitives)
		{
			GatherDynamicMeshElementsForEditorPrimitive(PrimitiveSceneInfos[SceneData::FPrimitiveId { (int32)PrimitiveIndex.Index }], PrimitiveIndex.ViewMask);
		}
#endif
	}, TStatId{}, nullptr, ENamedThreads::GetRenderThread_Local());
}

UE::Tasks::FTask FDynamicMeshElementContext::LaunchAsyncTask(FDynamicPrimitiveIndexQueue* PrimitiveIndexQueue, UE::Tasks::ETaskPriority TaskPriority)
{
	return Pipe.Launch(UE_SOURCE_LOCATION, [this, PrimitiveIndexQueue]
	{
		FTaskTagScope Scope(ETaskTag::EParallelRenderingThread);

		SCOPED_NAMED_EVENT(GatherDynamicMeshElements, FColor::Magenta);

		FDynamicPrimitiveIndex PrimitiveIndex;

		while (PrimitiveIndexQueue->Pop(PrimitiveIndex))
		{
			GatherDynamicMeshElementsForPrimitive(PrimitiveSceneInfos[SceneData::FPrimitiveId { (int32)PrimitiveIndex.Index }], PrimitiveIndex.ViewMask);
		}

#if WITH_EDITOR
		while (PrimitiveIndexQueue->PopEditor(PrimitiveIndex))
		{
			GatherDynamicMeshElementsForEditorPrimitive(PrimitiveSceneInfos[SceneData::FPrimitiveId { (int32)PrimitiveIndex.Index }], PrimitiveIndex.ViewMask);
		}
#endif
	}, TaskPriority);
}

void FDynamicMeshElementContext::GatherDynamicMeshElementsForPrimitive(FPrimitiveSceneInfo* Primitive, uint8 ViewMask)
{
	SCOPED_NAMED_EVENT(DynamicPrimitive, FColor::Magenta);

	TArray<int32, TInlineAllocator<4>> MeshBatchCountBefore;
	MeshBatchCountBefore.SetNumUninitialized(Views.Num());
	for (int32 ViewIndex = 0; ViewIndex < Views.Num(); ViewIndex++)
	{
		MeshBatchCountBefore[ViewIndex] = MeshCollector.GetMeshBatchCount(ViewIndex);
	}

	MeshCollector.SetPrimitive(Primitive->Proxy, Primitive->DefaultDynamicHitProxyId);

	// If Custom Render Passes aren't in use, there will be only one group, which is the common case.
	if (ViewFamilyGroups.Num() == 1 || Primitive->Proxy->SinglePassGDME())
	{
		Primitive->Proxy->GetDynamicMeshElements(FirstViewFamily.AllViews, FirstViewFamily, ViewMask, MeshCollector);
	}
	else
	{
		for (FViewFamilyGroup& Group : ViewFamilyGroups)
		{
			if (uint8 MaskedViewMask = ViewMask & Group.ViewSubsetMask)
			{
				Primitive->Proxy->GetDynamicMeshElements(FirstViewFamily.AllViews, *Group.Family, MaskedViewMask, MeshCollector);
			}
		}
	}

	for (int32 ViewIndex = 0; ViewIndex < Views.Num(); ViewIndex++)
	{
		FViewInfo& View = *Views[ViewIndex];

		if (ViewMask & (1 << ViewIndex))
		{
			FDynamicPrimitive& DynamicPrimitive = DynamicPrimitives.Emplace_GetRef();
			DynamicPrimitive.PrimitiveIndex = Primitive->GetSceneDataId();
			DynamicPrimitive.ViewIndex = ViewIndex;
			DynamicPrimitive.StartElementIndex = MeshBatchCountBefore[ViewIndex];
			DynamicPrimitive.EndElementIndex = MeshCollector.GetMeshBatchCount(ViewIndex);
		}
	}
}

void FDynamicMeshElementContext::GatherDynamicMeshElementsForEditorPrimitive(FPrimitiveSceneInfo* Primitive, uint8 ViewMask)
{
#if WITH_EDITOR
	EditorMeshCollector.SetPrimitive(Primitive->Proxy, Primitive->DefaultDynamicHitProxyId);

	// If Custom Render Passes aren't in use, there will be only one group, which is the common case.
	if (ViewFamilyGroups.Num() == 1 || Primitive->Proxy->SinglePassGDME())
	{
		Primitive->Proxy->GetDynamicMeshElements(FirstViewFamily.AllViews, FirstViewFamily, ViewMask, EditorMeshCollector);
	}
	else
	{
		for (FViewFamilyGroup& Group : ViewFamilyGroups)
		{
			if (uint8 MaskedViewMask = ViewMask & Group.ViewSubsetMask)
			{
				Primitive->Proxy->GetDynamicMeshElements(FirstViewFamily.AllViews, *Group.Family, MaskedViewMask, EditorMeshCollector);
			}
		}
	}
#endif
}

void FDynamicMeshElementContext::Finish()
{
	MeshCollector.Finish();

#if WITH_EDITOR
	if (GIsEditor)
	{
		EditorMeshCollector.Finish();
	}
#endif

	DynamicVertexBuffer.Commit();
	DynamicIndexBuffer.Commit();
	RHICmdList->FinishRecording();

	// Even though task dependencies are setup so all work is done by this point, we still have to wait on the
	// pipe to clear out its internal state. Otherwise it can assert that it still has work at shutdown.
	Pipe.WaitUntilEmpty();
}

FDynamicMeshElementContextContainer::~FDynamicMeshElementContextContainer()
{
	check(CommandLists.IsEmpty());
}

UE::Tasks::FTask FDynamicMeshElementContextContainer::LaunchAsyncTask(FDynamicPrimitiveIndexQueue* PrimitiveIndexQueue, int32 Index, UE::Tasks::ETaskPriority TaskPriority)
{
	return Contexts[Index]->LaunchAsyncTask(PrimitiveIndexQueue, TaskPriority);
}

FGraphEventRef FDynamicMeshElementContextContainer::LaunchRenderThreadTask(FDynamicPrimitiveIndexList&& PrimitiveIndexList)
{
	return Contexts.Last()->LaunchRenderThreadTask(MoveTemp(PrimitiveIndexList));
}

void FDynamicMeshElementContextContainer::Init(FSceneRenderer& SceneRenderer, int32 NumAsyncContexts)
{
	const int32 NumRenderThreadContexts = 1;
	const int32 NumContexts = NumAsyncContexts + NumRenderThreadContexts;
	Views = SceneRenderer.AllViews;
	Contexts.Reserve(NumContexts);
	CommandLists.Reserve(Contexts.Num());

	for (int32 Index = 0; Index < NumContexts; ++Index)
	{
		FDynamicMeshElementContext* Context = SceneRenderer.Allocator.Create<FDynamicMeshElementContext>(SceneRenderer);
		Contexts.Emplace(Context);
		CommandLists.Emplace(Context->RHICmdList);
	}
}

void FDynamicMeshElementContextContainer::MergeContexts(TArray<FDynamicPrimitive, SceneRenderingAllocator>& OutDynamicPrimitives)
{
	SCOPED_NAMED_EVENT(MergeGatherDynamicMeshElementContexts, FColor::Magenta);

	check(!Views.IsEmpty());

	// Fast path for one context; just move the memory instead of copying.
	if (Contexts.Num() == 1)
	{
		FDynamicMeshElementContext* Context = Contexts[0];
		OutDynamicPrimitives = MoveTemp(Context->DynamicPrimitives);

		for (int32 ViewIndex = 0; ViewIndex < Views.Num(); ++ViewIndex)
		{
			FViewInfo& View = *Views[ViewIndex];
			FDynamicMeshElementContext::FViewMeshArrays& ViewMeshArrays = Context->ViewMeshArraysPerView[ViewIndex];

			View.SimpleElementCollector = MoveTemp(ViewMeshArrays.SimpleElementCollector);
			View.DynamicMeshElements    = MoveTemp(ViewMeshArrays.DynamicMeshElements);

#if WITH_EDITOR
			View.EditorSimpleElementCollector = MoveTemp(ViewMeshArrays.EditorSimpleElementCollector);
			View.DynamicEditorMeshElements    = MoveTemp(ViewMeshArrays.DynamicEditorMeshElements);
#endif

#if UE_ENABLE_DEBUG_DRAWING
			View.DebugSimpleElementCollector = MoveTemp(ViewMeshArrays.DebugSimpleElementCollector);
#endif
		}
	}
	// >1 context means we have to merge the containers.
	else
	{
		struct FViewAllocationInfo
		{
			FSimpleElementCollector::FAllocationInfo SimpleElementCollector;
			uint32 NumDynamicMeshElements = 0;
#if WITH_EDITOR
			FSimpleElementCollector::FAllocationInfo EditorSimpleElementCollector;
			uint32 NumDynamicEditorMeshElements = 0;
#endif
#if UE_ENABLE_DEBUG_DRAWING
			FSimpleElementCollector::FAllocationInfo DebugSimpleElementCollector;
#endif
		};

		TArray<FViewAllocationInfo, TInlineAllocator<2>> AllocationInfosPerView;
		AllocationInfosPerView.AddDefaulted(Views.Num());
		uint32 NumDynamicPrimitives = 0;

		for (FDynamicMeshElementContext* Context : Contexts)
		{
			NumDynamicPrimitives += Context->DynamicPrimitives.Num();
			check(AllocationInfosPerView.Num() == Context->ViewMeshArraysPerView.Num());

			// Accumulate allocation info for each context in order to reserve container memory once.
			for (int32 ViewIndex = 0; ViewIndex < AllocationInfosPerView.Num(); ++ViewIndex)
			{
				const FDynamicMeshElementContext::FViewMeshArrays& ViewMeshArrays = Context->ViewMeshArraysPerView[ViewIndex];
				FViewAllocationInfo& AllocationInfo = AllocationInfosPerView[ViewIndex];

				ViewMeshArrays.SimpleElementCollector.AddAllocationInfo(AllocationInfo.SimpleElementCollector);
				AllocationInfo.NumDynamicMeshElements += ViewMeshArrays.DynamicMeshElements.Num();
#if WITH_EDITOR
				ViewMeshArrays.EditorSimpleElementCollector.AddAllocationInfo(AllocationInfo.EditorSimpleElementCollector);
				AllocationInfo.NumDynamicEditorMeshElements += ViewMeshArrays.DynamicEditorMeshElements.Num();
#endif
#if UE_ENABLE_DEBUG_DRAWING
				ViewMeshArrays.DebugSimpleElementCollector.AddAllocationInfo(AllocationInfo.DebugSimpleElementCollector);
#endif
			}
		}

		OutDynamicPrimitives.Reserve(NumDynamicPrimitives);

		// Reserve memory for merged containers.
		for (int32 ViewIndex = 0; ViewIndex < Views.Num(); ++ViewIndex)
		{
			FViewAllocationInfo& AllocationInfo = AllocationInfosPerView[ViewIndex];
			FViewInfo& View = *Views[ViewIndex];

			View.SimpleElementCollector.Reserve(AllocationInfo.SimpleElementCollector);
			View.DynamicMeshElements.Reserve(AllocationInfo.NumDynamicMeshElements);
#if WITH_EDITOR
			View.EditorSimpleElementCollector.Reserve(AllocationInfo.EditorSimpleElementCollector);
			View.DynamicEditorMeshElements.Reserve(AllocationInfo.NumDynamicEditorMeshElements);
#endif
#if UE_ENABLE_DEBUG_DRAWING
			View.DebugSimpleElementCollector.Reserve(AllocationInfo.DebugSimpleElementCollector);
#endif

			// Reset dynamic element count to use as offset for copying ranges in the next loop.
			AllocationInfo.NumDynamicMeshElements = 0;
		}

		for (FDynamicMeshElementContext* Context : Contexts)
		{
			for (FDynamicPrimitive DynamicPrimitive : Context->DynamicPrimitives)
			{
				const uint32 NumDynamicMeshElements = AllocationInfosPerView[DynamicPrimitive.ViewIndex].NumDynamicMeshElements;

				// Offset the dynamic element range by the current number of meshes in the final container.
				DynamicPrimitive.StartElementIndex += NumDynamicMeshElements;
				DynamicPrimitive.EndElementIndex   += NumDynamicMeshElements;

				OutDynamicPrimitives.Emplace(DynamicPrimitive);

				Views[DynamicPrimitive.ViewIndex]->DynamicMeshElementRanges[DynamicPrimitive.PrimitiveIndex] = FInt32Vector2(DynamicPrimitive.StartElementIndex, DynamicPrimitive.EndElementIndex);
			}

			for (int32 ViewIndex = 0; ViewIndex < Views.Num(); ++ViewIndex)
			{
				FViewInfo& View = *Views[ViewIndex];
				FDynamicMeshElementContext::FViewMeshArrays& ViewMeshArrays = Context->ViewMeshArraysPerView[ViewIndex];

				AllocationInfosPerView[ViewIndex].NumDynamicMeshElements += ViewMeshArrays.DynamicMeshElements.Num();

				View.SimpleElementCollector.Append(ViewMeshArrays.SimpleElementCollector);
				View.DynamicMeshElements.Append(ViewMeshArrays.DynamicMeshElements);
#if WITH_EDITOR
				View.EditorSimpleElementCollector.Append(ViewMeshArrays.EditorSimpleElementCollector);
				View.DynamicEditorMeshElements.Append(ViewMeshArrays.DynamicEditorMeshElements);
#endif
#if UE_ENABLE_DEBUG_DRAWING
				View.DebugSimpleElementCollector.Append(ViewMeshArrays.DebugSimpleElementCollector);
#endif
			}

			Context->DynamicPrimitives.Empty();
			Context->ViewMeshArraysPerView.Empty();
		}
	}
}

void FDynamicMeshElementContextContainer::Submit(FRHICommandListImmediate& RHICmdList)
{
	for (FDynamicMeshElementContext* Context : Contexts)
	{
		Context->Finish();
	}

	RHICmdList.QueueAsyncCommandListSubmit(CommandLists);
	CommandLists.Empty();
}

///////////////////////////////////////////////////////////////////////////////

FVisibilityTaskData::FVisibilityTaskData(FRHICommandListImmediate& InRHICmdList, FSceneRenderer& InSceneRenderer)
	: RHICmdList(InRHICmdList)
	, SceneRenderer(InSceneRenderer)
	, Scene(*SceneRenderer.Scene)
	, Views(SceneRenderer.AllViews)
	, ViewFamily(SceneRenderer.ViewFamily)
	, ShadingPath(GetFeatureLevelShadingPath(Scene.GetFeatureLevel()))
	, TaskConfig(Scene, Views, UE::Renderer::PrimitiveOcclusion::ShouldRecordBounds(InSceneRenderer))
	, bAddNaniteRelevance(InSceneRenderer.ShouldRenderNanite())
	, bAddLightmapDensityCommands(ViewFamily.EngineShowFlags.As<FViewModeShowFlags>().LightMapDensity&& AllowDebugViewmodes())
	, bAddDebugViewModeCommands(HasDebugViewPass(ViewFamily))
{
	Tasks.bWaitingAllowed = TaskConfig.Schedule == EVisibilityTaskSchedule::Parallel;
}

void FVisibilityTaskData::LaunchVisibilityTasks(const UE::Tasks::FTask& BeginInitVisibilityPrerequisites)
{
	SCOPED_NAMED_EVENT(LaunchVisibilityTasks, FColor::Magenta);
	ViewPackets.Reserve(Views.Num());

	for (int32 ViewIndex = 0; ViewIndex < Views.Num(); ++ViewIndex)
	{
		if (Views[ViewIndex]->bIsSinglePassStereo && Views[ViewIndex]->StereoPass == EStereoscopicPass::eSSP_SECONDARY)
		{
			continue;
		}

		// Each non-vestigial view gets its own visibility task packet which contains all the state to manage the task graph for a view.
		FVisibilityViewPacket& ViewPacket = ViewPackets.Emplace_GetRef(*this, Scene, *Views[ViewIndex], ViewIndex);

		// Each respective stage of visibility for each view is connected to its corresponding task event in order to track when all views complete each stage.
		Tasks.LightVisibility.AddPrerequisites(ViewPacket.Tasks.LightVisibility);
		Tasks.FrustumCull.AddPrerequisites(ViewPacket.Tasks.FrustumCull);
		Tasks.OcclusionCull.AddPrerequisites(ViewPacket.Tasks.OcclusionCull);
		Tasks.ComputeRelevance.AddPrerequisites(ViewPacket.Tasks.ComputeRelevance);

		if (ViewPacket.ViewState)
		{
			SCOPE_CYCLE_COUNTER(STAT_DecompressPrecomputedOcclusion);
			ViewPacket.View.PrecomputedVisibilityData = ViewPacket.ViewState->ResolvePrecomputedVisibilityData(ViewPacket.View, &Scene);

			if (ViewPacket.View.PrecomputedVisibilityData)
			{
				SceneRenderer.bUsedPrecomputedVisibility = true;
			}
		}
	}

	// Each relevance task should have this as a prerequisite, but in case there aren't any tasks we make it explicit.
	Tasks.ComputeRelevance.AddPrerequisites(Scene.GetCacheMeshDrawCommandsTask());

	// Wait on the GPU skin update task prior to GDME.
	Tasks.DynamicMeshElementsPrerequisites.AddPrerequisites(Scene.GetGPUSkinUpdateTask());

	bool bAllocatePrimitiveViewMasks = true;

	if (TaskConfig.Schedule == EVisibilityTaskSchedule::Parallel)
	{
		if (ViewPackets.Num() == 1)
		{
			// When using a single view, dynamic mesh elements are pushed into a pipe that is executed on the render thread which allows for some overlap with compute relevance work.
			DynamicMeshElements.CommandPipe = Allocator.Create<TCommandPipe<FDynamicPrimitiveIndexList>>(TEXT("GatherDynamicMeshElementsPipe"));

			DynamicMeshElements.CommandPipe->SetCommandFunction([this](FDynamicPrimitiveIndexList&& DynamicPrimitiveIndexList)
			{
				GatherDynamicMeshElements(MoveTemp(DynamicPrimitiveIndexList));
			});

			DynamicMeshElements.CommandPipe->SetPrerequisiteTask(Tasks.DynamicMeshElementsPrerequisites);

			Tasks.DynamicMeshElementsPipe = FGraphEvent::CreateGraphEvent();

			DynamicMeshElements.CommandPipe->SetEmptyFunction([this]
			{
				Tasks.DynamicMeshElementsPipe->DispatchSubsequents();
				Tasks.DynamicMeshElements.Trigger();
			});

			// Take a reference that is released when the relevance pipe has completed. We only need to take one since there can only be one view.
			DynamicMeshElements.CommandPipe->AddNumCommands(1);

			// We don't need the primitive view masks when in parallel mode with a single view.
			bAllocatePrimitiveViewMasks = false;
		}
	}

	if (bAllocatePrimitiveViewMasks)
	{
		DynamicMeshElements.PrimitiveViewMasks = Allocator.Create<FDynamicPrimitiveViewMasks>();
		DynamicMeshElements.PrimitiveViewMasks->Primitives.SetNumZeroed(Scene.GetMaxPersistentPrimitiveIndex());

	#if WITH_EDITOR
		if (GIsEditor)
		{
			DynamicMeshElements.PrimitiveViewMasks->EditorPrimitives.SetNumZeroed(Scene.GetMaxPersistentPrimitiveIndex());
		}
	#endif
	}

	DynamicMeshElements.ContextContainer.Init(SceneRenderer, GetNumDynamicMeshElementTasks());
	DynamicMeshElements.ViewCommandsPerView.SetNum(Views.Num());

	// TODO: Replace ReadAll with explicit reads of the light data arrays ComputeLightVisibility uses.
	auto Parameters = Scene.LightSceneData.MakeParameters()
		.ReadAll(Scene.LightSceneData);

	Tasks.ComputeLightVisibility = SceneData::AddProcessingTask(Parameters,	{ .Priority = TaskConfig.TaskPriority }, [this]
	{
		FTaskTagScope Scope(ETaskTag::EParallelRenderingThread);
		SceneRenderer.ComputeLightVisibility();

	});
	Tasks.LightVisibility.AddPrerequisites(Tasks.ComputeLightVisibility);

	if (TaskConfig.Schedule == EVisibilityTaskSchedule::Parallel)
	{
		SceneRenderer.WaitOcclusionTests(RHICmdList);

		// Parallel occlusion culling is not supported on mobile
		check(!Views.IsEmpty())
		checkf(!Views[0]->UsesMobileMultiViewShaders(), TEXT("This culling path was not tested with MMV"));

		// Declare the scene data read by BeginInitVisibility and the cull tasks it spawns, so they are ordered
		// after pending writers (the octree update task) by prerequisites instead of racing them through
		// unsynchronized root-context access from workers. Tasks.FrustumCull completes after all of them.
		auto SceneDataParams = Scene.PrimitiveData.MakeParameters()
			.Read(Scene.PrimitiveData.SceneInfos)
			.Read(Scene.PrimitiveData.PrimitiveBounds)
			.Read(Scene.PrimitiveData.PrimitiveSceneProxies)
			.Read(Scene.PrimitiveData.OcclusionFlags)
			// The hierarchical culling query reads the relevances for the GPU-LOD ranges. The writer
			// (AddStaticMeshesTask) already precedes the visibility kick through the PostStaticMeshUpdate
			// callback, so this does not gate cull on the command caching.
			.Read(Scene.GetExtension<FStaticMeshSceneExtension>().GetStaticMeshes());

		if (TaskConfig.bUseVisibilityOctree)
		{
			FPrimitiveOctreeExtension& OctreeExtension = Scene.GetExtension<FPrimitiveOctreeExtension>();
			SceneDataParams.Read(OctreeExtension.Octree).Read(OctreeExtension.ElementIds);
		}

#if RHI_RAYTRACING
		if (const FRayTracingSceneExtension* RayTracingSceneExtension = Scene.GetExtensionPtr<FRayTracingSceneExtension>())
		{
			SceneDataParams.Read(RayTracingSceneExtension->PrimitiveRayTracingGroupIds);
		}
#endif

		TArray<UE::Tasks::FTask> InitVisibilityPrerequisites;
		InitVisibilityPrerequisites.Add(BeginInitVisibilityPrerequisites);
		const SceneData::FTaskAccessHandle SceneDataAccess = SceneData::DeclareExternalTaskAccess(SceneDataParams, /*bIsRunningAsync*/ true, InitVisibilityPrerequisites, Tasks.FrustumCull, TEXT("VisibilityCullTasks"));

		// The relevance stage also reads the static mesh arrays and the hierarchical culling info (through
		// ComputePrimitiveMeshLODs). Declared as a separate context so the cull tasks are not gated on the
		// static mesh build; the derived writer prerequisites gate only the relevance packet tasks.
		auto RelevanceParams = Scene.PrimitiveData.MakeParameters()
			.Read(Scene.PrimitiveData.SceneInfos)
			.Read(Scene.PrimitiveData.PrimitiveBounds)
			.Read(Scene.PrimitiveData.PrimitiveSceneProxies)
			.Read(Scene.PrimitiveData.PrimitiveFlagsCompact)
			// Draw command emission reads the instance data offsets (GetMDCIdInfo).
			.Read(Scene.PrimitiveData.InstanceDataAllocations);

		Scene.GetExtension<FStaticMeshSceneExtension>().DeclareReadAccess(RelevanceParams);
		Scene.GetExtension<FSceneCulling>().DeclareCullingInfoReadAccess(RelevanceParams);
		UE::InstanceLODOverrides::DeclareReadAccess(Scene, RelevanceParams);

		TArray<UE::Tasks::FTask> AccessPrerequisites;
		Tasks.RelevanceAccess = SceneData::DeclareExternalTaskAccess(RelevanceParams, /*bIsRunningAsync*/ true, AccessPrerequisites, Tasks.ComputeRelevance, TEXT("VisibilityRelevanceTasks"));
		Tasks.RelevanceAccessPrerequisites.AddPrerequisites(AccessPrerequisites);

		for (FVisibilityViewPacket& ViewPacket : ViewPackets)
		{
			if (ViewPacket.OcclusionCull.ContextIfParallel)
			{
				ViewPacket.OcclusionCull.ContextIfParallel->Map(RHICmdList);
			}

			Tasks.BeginInitVisibility.AddPrerequisites(UE::Tasks::Launch(UE_SOURCE_LOCATION, [&ViewPacket, SceneDataAccess]
			{
				FTaskTagScope Scope(ETaskTag::EParallelRenderingThread);
				SceneData::FTaskAccessScope AccessScope(SceneDataAccess);
				ViewPacket.BeginInitVisibility();

			}, InitVisibilityPrerequisites, TaskConfig.TaskPriority));
		}

		// Static relevance is finalized for ALL views after each view completes static mesh filtering tasks.
		Tasks.FinalizeRelevance = UE::Tasks::Launch(UE_SOURCE_LOCATION, [this]
		{
			TRACE_CPUPROFILER_EVENT_SCOPE(FSceneRenderer_FinalizeStaticRelevance);

			for (FVisibilityViewPacket& ViewPacket : ViewPackets)
			{
				ViewPacket.Relevance.Context->Finalize();
			}

		}, Tasks.ComputeRelevance, TaskConfig.TaskPriority);
	}

	// Relevance reads which skinned meshes still draw their cached static meshes.
	Scene.GetExtension<FSkinningSceneExtension>().DeclareRasterModeReadAccess(Tasks.RelevanceAccessPrerequisites);

	// All task events are connected to prerequisites now and can be safely triggered.
	Tasks.RelevanceAccessPrerequisites.Trigger();
	Tasks.BeginInitVisibility.Trigger();
	Tasks.LightVisibility.Trigger();
	Tasks.FrustumCull.Trigger();
	Tasks.OcclusionCull.Trigger();
	Tasks.ComputeRelevance.Trigger();
}

void FVisibilityTaskData::GatherDynamicMeshElements(FDynamicPrimitiveIndexList&& DynamicPrimitiveIndexList)
{
	FDynamicPrimitiveIndexList RenderThreadDynamicPrimitiveIndexList;

	const int32 NumAsyncContexts = DynamicMeshElements.ContextContainer.GetNumAsyncContexts();

	if (NumAsyncContexts > 0)
	{
		const auto PrimitiveSceneProxies = Scene.PrimitiveData.PrimitiveSceneProxies.GetReadView();

		const auto FilterDynamicPrimitives = [&PrimitiveSceneProxies] (FDynamicPrimitiveIndexList::FList& Primitives, FDynamicPrimitiveIndexList::FList& RenderThreadPrimitives)
		{
			for (int32 Index = 0; Index < Primitives.Num(); )
			{
				const FDynamicPrimitiveIndex PrimitiveIndex = Primitives[Index];

				if (!PrimitiveSceneProxies[SceneData::FPrimitiveId { (int32)PrimitiveIndex.Index }]->SupportsParallelGDME())
				{
					RenderThreadPrimitives.Emplace(PrimitiveIndex);
					Primitives.RemoveAtSwap(Index, EAllowShrinking::No);
				}
				else
				{
					Index++;
				}
			}
		};

		FilterDynamicPrimitives(DynamicPrimitiveIndexList.Primitives, RenderThreadDynamicPrimitiveIndexList.Primitives);
#if WITH_EDITOR
		FilterDynamicPrimitives(DynamicPrimitiveIndexList.EditorPrimitives, RenderThreadDynamicPrimitiveIndexList.EditorPrimitives);
#endif
	}
	else
	{
		RenderThreadDynamicPrimitiveIndexList = MoveTemp(DynamicPrimitiveIndexList);
		DynamicPrimitiveIndexList = {};
	}

	if (!RenderThreadDynamicPrimitiveIndexList.IsEmpty())
	{
		DynamicMeshElements.ContextContainer.LaunchRenderThreadTask(MoveTemp(RenderThreadDynamicPrimitiveIndexList));
	}

	if (!DynamicPrimitiveIndexList.IsEmpty())
	{
		FDynamicPrimitiveIndexQueue* Queue = Allocator.Create<FDynamicPrimitiveIndexQueue>(MoveTemp(DynamicPrimitiveIndexList));

		for (int32 Index = 0; Index < DynamicMeshElements.ContextContainer.GetNumAsyncContexts(); ++Index)
		{
			Tasks.DynamicMeshElements.AddPrerequisites(DynamicMeshElements.ContextContainer.LaunchAsyncTask(Queue, Index, TaskConfig.TaskPriority));
		}
	}
}

void FVisibilityTaskData::GatherDynamicMeshElements(const FDynamicPrimitiveViewMasks& DynamicPrimitiveViewMasks)
{
	SCOPED_NAMED_EVENT(GatherDynamicMeshElements, FColor::Magenta);

	Tasks.DynamicMeshElementsPrerequisites.Wait();

	const auto GetPrimaryViewMask = [this] (uint8 ViewMask) -> uint8
	{
		// If a mesh is visible in a secondary view, mark it as visible in the primary view
		uint8 ViewMaskFinal = ViewMask;

		for (int32 ViewIndex = 0; ViewIndex < Views.Num(); ViewIndex++)
		{
			const FViewInfo& View = *Views[ViewIndex];

			if (ViewMask & (1 << ViewIndex) && IStereoRendering::IsASecondaryView(View))
			{
				ViewMaskFinal |= 1 << Views[ViewIndex]->PrimaryViewIndex;
			}
		}

		return ViewMaskFinal;
	};

	FDynamicPrimitiveIndexList DynamicPrimitiveIndexList;
	DynamicPrimitiveIndexList.Primitives.Reserve(128);

	const int32 NumPrimitives = DynamicPrimitiveViewMasks.Primitives.Num();

	for (int32 PrimitiveIndex = 0; PrimitiveIndex < NumPrimitives; ++PrimitiveIndex)
	{
		const uint8 ViewMask = DynamicPrimitiveViewMasks.Primitives[SceneData::FPrimitiveId { PrimitiveIndex }];

		if (ViewMask != 0)
		{
			DynamicPrimitiveIndexList.Primitives.Emplace(PrimitiveIndex, GetPrimaryViewMask(ViewMask));
		}
	}

#if WITH_EDITOR
	if (GIsEditor)
	{
		DynamicPrimitiveIndexList.EditorPrimitives.Reserve(128);

		for (int32 PrimitiveIndex = 0; PrimitiveIndex < NumPrimitives; ++PrimitiveIndex)
		{
			const uint8 ViewMask = DynamicPrimitiveViewMasks.EditorPrimitives[SceneData::FPrimitiveId { PrimitiveIndex }];

			if (ViewMask != 0)
			{
				DynamicPrimitiveIndexList.EditorPrimitives.Emplace(PrimitiveIndex, GetPrimaryViewMask(ViewMask));
			}
		}
	}
#endif

	GatherDynamicMeshElements(MoveTemp(DynamicPrimitiveIndexList));
	Tasks.DynamicMeshElements.Trigger();
}

void FVisibilityTaskData::SetupMeshPasses(FExclusiveDepthStencil::Type BasePassDepthStencilAccess, FInstanceCullingManager& InstanceCullingManager)
{
	DynamicMeshElements.ContextContainer.MergeContexts(DynamicMeshElements.DynamicPrimitives);

	{
		SCOPED_NAMED_EVENT(DynamicRelevance, FColor::Magenta);

		TArray<bool, TInlineAllocator<LUMEN_MAX_VIEWS>> IsLumenTranslucencyRadianceCacheEnabledForView;
		IsLumenTranslucencyRadianceCacheEnabledForView.Reserve(Views.Num());

		TArray<bool, TInlineAllocator<LUMEN_MAX_VIEWS>> IsFrontLayerTranslucencyEnabledForView;
		IsFrontLayerTranslucencyEnabledForView.Reserve(Views.Num());

		for (FViewInfo* View : Views)
		{
			View->DynamicMeshElementsPassRelevance.SetNum(View->DynamicMeshElements.Num());

			IsLumenTranslucencyRadianceCacheEnabledForView.Add(ShouldRenderLumenDiffuseGI(&Scene, *View));
			IsFrontLayerTranslucencyEnabledForView.Add(ShouldRenderFrontLayerTranslucency(*View));
		}

		const bool bIsTLVUsingVoxelMarking = IsTranslucencyLightingVolumeUsingVoxelMarking();

		const auto SceneInfos = Scene.PrimitiveData.SceneInfos.GetReadView();
		const auto ScenePrimitiveBounds = Scene.PrimitiveData.PrimitiveBounds.GetReadView();
		const UE::InstanceLODOverrides::FOverrides InstanceLODOverrides = UE::InstanceLODOverrides::Get(Scene);

		for (FDynamicPrimitive DynamicPrimitive : DynamicMeshElements.DynamicPrimitives)
		{
			FPrimitiveSceneInfo* PrimitiveSceneInfo = SceneInfos[DynamicPrimitive.PrimitiveIndex];
			const UE::InstanceLODOverrides::FRange InstanceLODRange = InstanceLODOverrides.GetRange(SceneData::FPrimitiveId{ DynamicPrimitive.PrimitiveIndex });
			const FPrimitiveBounds& Bounds = ScenePrimitiveBounds[DynamicPrimitive.PrimitiveIndex];
			FViewInfo& View = *Views[DynamicPrimitive.ViewIndex];
			const FPrimitiveViewRelevance& ViewRelevance = View.PrimitiveViewRelevanceMap[DynamicPrimitive.PrimitiveIndex];

			const bool bIsLumenTranslucencyRadianceCacheEnabled = IsLumenTranslucencyRadianceCacheEnabledForView[DynamicPrimitive.ViewIndex];
			const bool bIsFrontLayerTranslucencyEnabled = IsFrontLayerTranslucencyEnabledForView[DynamicPrimitive.ViewIndex];

			for (int32 ElementIndex = DynamicPrimitive.StartElementIndex; ElementIndex < DynamicPrimitive.EndElementIndex; ++ElementIndex)
			{
				const FMeshBatchAndRelevance& MeshBatch = View.DynamicMeshElements[ElementIndex];
				FMeshPassMask& PassRelevance = View.DynamicMeshElementsPassRelevance[ElementIndex];

				const bool bSubmitsToUnculledPasses = InstanceLODRange.IsDrawnWithoutInstanceCulling(MeshBatch.Mesh->LODIndex);

				ComputeDynamicMeshRelevance(
					ShadingPath,
					bAddLightmapDensityCommands,
					bAddDebugViewModeCommands,
					bIsLumenTranslucencyRadianceCacheEnabled,
					bIsTLVUsingVoxelMarking,
					bIsFrontLayerTranslucencyEnabled,
					bSubmitsToUnculledPasses,
					ViewRelevance,
					MeshBatch,
					View,
					PassRelevance,
					PrimitiveSceneInfo,
					Bounds);
			}
		}
	}

	for (int32 ViewIndex = 0; ViewIndex < Views.Num(); ViewIndex++)
	{
		FViewInfo& View = *Views[ViewIndex];

	#if !(UE_BUILD_SHIPPING || UE_BUILD_TEST)
		FSceneViewState* ViewState = GetSceneViewState(View);

		// if we are freezing the scene, then remember the primitives that are rendered.
		if (ViewState && ViewState->bIsFreezing)
		{
			const auto PrimitiveComponentIds = Scene.PrimitiveData.PrimitiveComponentIds.GetReadView();
			for (FSceneRendererPrimitiveBitArray::FIterator BitIt(View.PrimitiveVisibilityMap); BitIt; ++BitIt)
			{
				ViewState->FrozenPrimitives.Add(PrimitiveComponentIds[BitIt.GetIndex()]);
			}
		}
	#endif

		if (!View.ShouldRenderView())
		{
			continue;
		}

		FViewCommands& ViewCommands = DynamicMeshElements.ViewCommandsPerView[ViewIndex];

	#if !UE_BUILD_SHIPPING
		FViewDebugInfo::Get().ProcessPrimitives(&Scene, View, ViewCommands);
	#endif

		SceneRenderer.SetupMeshPass(View, BasePassDepthStencilAccess, ViewCommands, InstanceCullingManager);
	}
}

#if !(UE_BUILD_SHIPPING || UE_BUILD_TEST)
static void ActivateFrozenViewMatrices(FViewInfo& ViewInfo, FSceneViewState* ViewState)
{
	if (ViewState && ViewState->bIsFrozen)
	{
		check(ViewState->bIsFrozenViewMatricesCached);

		Swap(ViewInfo.ViewMatrices, ViewState->CachedViewMatrices);
		ViewState->bIsFrozenViewMatricesCached = false;
	}
}

static void RestoreUnfrozenViewMatrices(FViewInfo& ViewInfo, FSceneViewState* ViewState)
{
	if (ViewState && ViewState->bIsFrozen)
	{
		check(!ViewState->bIsFrozenViewMatricesCached);

		Swap(ViewInfo.ViewMatrices, ViewState->CachedViewMatrices);
		ViewState->bIsFrozenViewMatricesCached = true;
	}
}
#endif

void FVisibilityTaskData::ProcessRenderThreadTasks()
{
	SCOPE_CYCLE_COUNTER(STAT_ViewVisibilityTime);
	SCOPED_NAMED_EVENT(ProcessVisibilityTasks, FColor::Magenta);

	UE::Tasks::FTask VirtualTextureTask;

	StartGatherDynamicMeshElements();

	FPrimitiveRange PrimitiveRange;
	PrimitiveRange.Chunks = TaskConfig.TestedChunks;

	if (TaskConfig.Schedule == EVisibilityTaskSchedule::RenderThread)
	{
		for (FVisibilityViewPacket& ViewPacket : ViewPackets)
		{
		#if !(UE_BUILD_SHIPPING || UE_BUILD_TEST)
			ActivateFrozenViewMatrices(ViewPacket.View, ViewPacket.ViewState);
		#endif

			ViewPacket.BeginInitVisibility();
			UpdatePrimitiveFading(Scene, ViewPacket.View, ViewPacket.ViewState, PrimitiveRange);
		}

		SceneRenderer.WaitOcclusionTests(RHICmdList);

		for (FVisibilityViewPacket& ViewPacket : ViewPackets)
		{
			SCOPED_NAMED_EVENT(OcclusionCull, FColor::Magenta);
			const int32 NumCulledPrimitives = PrecomputedOcclusionCull(ViewPacket, PrimitiveRange);

			if (ViewPacket.OcclusionCull.ContextIfSerial)
			{
				ViewPacket.OcclusionCull.ContextIfSerial->Map(RHICmdList);
				ViewPacket.OcclusionCull.ContextIfSerial->AddPrimitives(PrimitiveRange);
				ViewPacket.OcclusionCull.ContextIfSerial->Unmap(RHICmdList);
			}

			if (NumCulledPrimitives > 0)
			{
				TaskConfig.OcclusionCull.NumCulledPrimitives.fetch_add(NumCulledPrimitives, std::memory_order_relaxed);
			}

			ViewPacket.Tasks.OcclusionCull.Trigger();
		}

		// Relevance requires that cached mesh commands be available first, and reads the instance LOD ranges.
		Scene.WaitForCacheMeshDrawCommandsTask();

		{
			SceneData::FParameters InstanceLODParams = Scene.PrimitiveData.MakeParameters();
			UE::InstanceLODOverrides::DeclareReadAccess(Scene, InstanceLODParams);
			SceneData::Wait(InstanceLODParams);
		}

		for (FVisibilityViewPacket& ViewPacket : ViewPackets)
		{
			ForEachSetBitInChunks(ViewPacket.View.PrimitiveVisibilityMap, PrimitiveRange.Chunks, [&ViewPacket](const FSceneRendererPrimitiveBitArray::FIterator& BitIt)
			{
				ViewPacket.Relevance.Context->AddPrimitive(BitIt.GetIndex());
			});
			ViewPacket.Relevance.Context->Finalize();
			ViewPacket.Tasks.ComputeRelevance.Trigger();
		}

		Tasks.bWaitingAllowed = true;

		check(DynamicMeshElements.PrimitiveViewMasks);
		GatherDynamicMeshElements(*DynamicMeshElements.PrimitiveViewMasks);

	#if !(UE_BUILD_SHIPPING || UE_BUILD_TEST)
		for (FVisibilityViewPacket& ViewPacket : ViewPackets)
		{
			RestoreUnfrozenViewMatrices(ViewPacket.View, ViewPacket.ViewState);
		}
	#endif
	}
	else
	{
		// The occlusion cull tasks block on these GPU results. Wait for them here first, so the render thread's
		// share of that wait is excluded from its critical path stat.
		for (FVisibilityViewPacket& ViewPacket : ViewPackets)
		{
			if (ViewPacket.OcclusionCull.ContextIfParallel)
			{
				ViewPacket.OcclusionCull.ContextIfParallel->WaitForLastOcclusionQueryResults();
			}
		}

		if (DynamicMeshElements.CommandPipe)
		{
			SCOPED_NAMED_EVENT(WaitForVisibilityTasks, FColor::Magenta);
			CSV_SCOPED_SET_WAIT_STAT(Visibility);

			// Wait on the command pipe first as it will be continually updating the render thread event (and process tasks while we wait).
			Tasks.DynamicMeshElementsPipe->Wait(ENamedThreads::GetRenderThread_Local());
		}
		else
		{
			Tasks.ComputeRelevance.Wait();
			check(DynamicMeshElements.PrimitiveViewMasks);
			GatherDynamicMeshElements(*DynamicMeshElements.PrimitiveViewMasks);
		}

		for (FVisibilityViewPacket& ViewPacket : ViewPackets)
		{
			if (ViewPacket.OcclusionCull.ContextIfParallel)
			{
				ViewPacket.OcclusionCull.ContextIfParallel->Unmap(RHICmdList);
			}
		}
	}

	// Now process all gather dynamic mesh element tasks that were queued up to run on the render thread.
	FTaskGraphInterface::Get().ProcessThreadUntilIdle(ENamedThreads::GetRenderThread_Local());

	Tasks.LightVisibility.Wait();
	Tasks.FinalizeRelevance.Wait();

	INC_DWORD_STAT_BY(STAT_ProcessedPrimitives, PrimitiveRange.GetMaxNumPrimitives() * Views.Num());
	INC_DWORD_STAT_BY(STAT_CulledPrimitives, TaskConfig.FrustumCull.NumCulledPrimitives);
	INC_DWORD_STAT_BY(STAT_OccludedPrimitives, TaskConfig.OcclusionCull.NumCulledPrimitives);

	TRACE_COUNTER_SET(Scene_Visibility_NumProcessedPrimitives, PrimitiveRange.GetMaxNumPrimitives() * Views.Num());
	TRACE_COUNTER_SET(Scene_Visibility_FrustumCull_NumPrimitivesPerTask, TaskConfig.FrustumCull.NumChunksPerTask * SceneData::FIdAllocator::ChunkSize);
	TRACE_COUNTER_SET(Scene_Visibility_FrustumCull_NumCulledPrimitives, TaskConfig.FrustumCull.NumCulledPrimitives);
	TRACE_COUNTER_SET(Scene_Visibility_OcclusionCull_NumCulledPrimitives, TaskConfig.OcclusionCull.NumCulledPrimitives);
	TRACE_COUNTER_SET(Scene_Visibility_OcclusionCull_NumTestedQueries, TaskConfig.OcclusionCull.NumTestedQueries);
	TRACE_COUNTER_SET(Scene_Visibility_Relevance_NumPrimitivesPerPacket, TaskConfig.Relevance.NumPrimitivesPerPacket);
}

void FVisibilityTaskData::FinishGatherDynamicMeshElements(FExclusiveDepthStencil::Type BasePassDepthStencilAccess, FInstanceCullingManager& InstanceCullingManager, FVirtualTextureUpdater* VirtualTextureUpdater)
{
	check(IsInRenderingThread());
	SCOPED_NAMED_EVENT(FinishDynamicMeshElements, FColor::Magenta);

	FVirtualTextureSystem::Get().WaitForTasks(VirtualTextureUpdater);
	Tasks.DynamicMeshElements.Wait();
	DynamicMeshElements.ContextContainer.Submit(RHICmdList);

	Tasks.MeshPassSetup = UE::Tasks::Launch(UE_SOURCE_LOCATION, [this, BasePassDepthStencilAccess, &InstanceCullingManager]
	{
		FTaskTagScope Scope(ETaskTag::EParallelRenderingThread);
		SetupMeshPasses(BasePassDepthStencilAccess, InstanceCullingManager);

	}, TaskConfig.TaskPriority);

	FSceneRenderer::DynamicReadBufferForInitViews.Commit(RHICmdList);
}

void FVisibilityTaskData::Finish()
{
	SCOPED_NAMED_EVENT(FinishVisibility, FColor::Magenta);

	Tasks.ComputeRelevance.Wait();
	Tasks.FinalizeRelevance.Wait();
	Tasks.DynamicMeshElements.Wait();
	Tasks.MeshPassSetup.Wait();

	ViewPackets.Empty();
	DynamicMeshElements.DynamicPrimitives.Empty();
	Allocator.BulkDelete();
	bFinished = true;
}

///////////////////////////////////////////////////////////////////////////////

bool FViewInfo::IsLargeCameraMovement(const FMatrix& PrevViewMatrix, const FVector& PrevViewOrigin, float CameraRotationThreshold, float CameraTranslationThreshold) const
{
	float RotationThreshold = FMath::Cos(FMath::DegreesToRadians(CameraRotationThreshold));
	float ViewRightAngle = ViewMatrices.GetWorldToView().GetColumn(0) | PrevViewMatrix.GetColumn(0);
	float ViewUpAngle = ViewMatrices.GetWorldToView().GetColumn(1) | PrevViewMatrix.GetColumn(1);
	float ViewDirectionAngle = ViewMatrices.GetWorldToView().GetColumn(2) | PrevViewMatrix.GetColumn(2);

	FVector Distance = FVector(ViewMatrices.GetViewOrigin()) - PrevViewOrigin;
	return 
		ViewRightAngle < RotationThreshold ||
		ViewUpAngle < RotationThreshold ||
		ViewDirectionAngle < RotationThreshold ||
		Distance.SizeSquared() > CameraTranslationThreshold * CameraTranslationThreshold;
}

void FSceneRenderer::PreVisibilityFrameSetup(FRDGBuilder& GraphBuilder)
{
	// Possible stencil dither optimization approach
	for (FViewInfo& View : Views)
	{
		View.bAllowStencilDither = DepthPass.bDitheredLODTransitionsUseStencil;
	}

	// Initialize InstanceFactor. AllViews includes CustomRenderPass views, which might possibly also require InstanceFactor to be correctly assigned.
	const int32 InstanceFactor = FMath::Max(1, GEngine->StereoRenderingDevice.IsValid() ? GEngine->StereoRenderingDevice->GetDesiredNumberOfViews(true) : 1);
	if (InstanceFactor > 1)
	{
		for (FViewInfo* View : AllViews)
		{
			if (View->bIsInstancedStereoEnabled && IStereoRendering::IsStereoEyeView(*View))
			{
				View->InstanceFactor = InstanceFactor;
			}
		}
	}
	
	FRHICommandListImmediate& RHICmdList = GraphBuilder.RHICmdList;
	
	if (GetRendererOutput() == ERendererOutput::FinalSceneColor)
	{
		FHairStrandsBookmarkParameters Parameters;
        bool bHasHairStrandsBookmarks = false;
		
		if (Scene && Views.Num() > 0 && !ViewFamily.EngineShowFlags.As<FEditorShowFlags>().HitProxies)
		{
			CreateHairStrandsBookmarkParameters(Scene, Views, AllViews, Parameters, false /*bComputeVisibleInstances*/);
			Parameters.TransientResources = Scene->GetExtension<FHairStrandsSceneExtension>().AllocateTransientResources(GraphBuilder, Views[0].ViewMatrices.GetPreViewTranslation());
			if (Parameters.HasInstances())
			{
				if (IsHairStrandsEnabled(EHairStrandsShaderType::All, Scene->GetShaderPlatform()))
				{
					// Need GPUSkinCache results to be available in order to get correct skel. mesh data
					Scene->GetGPUSkinCacheTask().Wait();

					// 1.Update binding surfaces
					// Prepare surface data (MeshLODData)
					RunHairStrandsBookmark(GraphBuilder, EHairStrandsBookmark::ProcessBindingSurfaceUpdate, Parameters);

					// 2. Prepare surface data for guides
					if (Views[0].AllowGPUParticleUpdate())
					{
						RunHairStrandsBookmark(GraphBuilder, EHairStrandsBookmark::ProcessGuideInterpolation, Parameters);
						bHasHairStrandsBookmarks = true;
					}
				}
			}
		}

		if (Scene)
		{
			Scene->GetExtension<FComputeTaskSceneExtension>().SubmitComputeWork(GraphBuilder, ComputeTaskExecutionGroup::BeginInitViews);
		}

		GetSceneExtensionsRenderers().PreComputeViewVisibility(GraphBuilder);

		// Notify the FX system that the scene is about to perform visibility checks.

		if (FXSystem && Views.IsValidIndex(0))
		{
			TArray<const FSceneViewFamily*, TInlineAllocator<2>> AllLinkedFamilies;
			EnumerateLinkedViewFamilies([&] (const FSceneViewFamily& Family)
			{
				AllLinkedFamilies.Emplace(&Family);
				return true;
			});
			FXSystem->PreInitViews(GraphBuilder, Views[0].AllowGPUParticleUpdate() && !ViewFamily.EngineShowFlags.As<FEditorShowFlags>().HitProxies, AllLinkedFamilies, &ViewFamily);
		}

		if(bHasHairStrandsBookmarks)
		{
			RunHairStrandsBookmark(GraphBuilder, EHairStrandsBookmark::ProcessGuideDeformation, Parameters);
		}

#if WITH_EDITOR
		// Draw lines to lights affecting this mesh if its selected.
		const FEditorSceneDataExtension* EditorSceneData =
			(ViewFamily.EngineShowFlags.As<FEditorShowFlags>().LightInfluences && Scene) ? Scene->GetExtensionPtr<FEditorSceneDataExtension>() : nullptr;
		if (EditorSceneData)
		{
			check(Scene);
			Scene->WaitForLightPrimitivePairTask();

			const auto SceneInfos = Scene->PrimitiveData.SceneInfos.GetReadView();
			const auto SelectedFilter = Scene->PrimitiveData.MakeFilter()
				.Any(EditorSceneData->PrimitivesSelected);
			for (SceneData::FPrimitiveId ScenePrimitiveId : Scene->PrimitiveData.GetIdView(SelectedFilter))
			{
				const FPrimitiveSceneInfo* PrimitiveSceneInfo = SceneInfos[ScenePrimitiveId];

				TArray<const FLightSceneProxy*> RelevantLights;
				Scene->GetRelevantLights_RenderThread(PrimitiveSceneInfo->Proxy, RelevantLights);

				for (const FLightSceneProxy* LightSceneProxy : RelevantLights)
				{
					bool bDynamic = true;
					bool bRelevant = false;
					bool bLightMapped = true;
					bool bShadowMapped = false;
					PrimitiveSceneInfo->Proxy->GetLightRelevance(LightSceneProxy, bDynamic, bRelevant, bLightMapped, bShadowMapped);

					if (bRelevant)
					{
						// Draw blue for light-mapped lights and orange for dynamic lights
						const FColor LineColor = bLightMapped ? FColor(0, 140, 255) : FColor(255, 140, 0);
						for (int32 ViewIndex = 0; ViewIndex < Views.Num(); ViewIndex++)
						{
							FViewInfo& View = Views[ViewIndex];
							FViewElementPDI LightInfluencesPDI(&View, nullptr, &View.DynamicPrimitiveCollector);
							LightInfluencesPDI.DrawLine(PrimitiveSceneInfo->Proxy->GetBounds().Origin, LightSceneProxy->GetLightToWorld().GetOrigin(), LineColor, SDPG_World);
						}
					}
				}
			}
		}
#endif

#if RHI_RAYTRACING
		if (Scene)
		{
			for (int32 ViewIndex = 0; ViewIndex < Views.Num(); ViewIndex++)
			{
				FViewInfo& View = Views[ViewIndex];
				View.bRayTracingFeedbackEnabled = Scene->RayTracingScene.IsRayTracingFeedbackEnabled();
			}
		}
#endif
	}

	for (const auto& ViewExtension : ViewFamily.ViewExtensions)
	{
		ViewExtension->PreInitViews_RenderThread(GraphBuilder);
	}
}

float ComputeAutomaticViewMipBias(float EffectivePrimaryResolutionFraction)
{
	float MipBias = -(FMath::Max(-FMath::Log2(EffectivePrimaryResolutionFraction), 0.0f)) + CVarAutomaticViewMipBiasOffset.GetValueOnAnyThread();
	MipBias = FMath::Clamp(FMath::Max(MipBias, CVarAutomaticViewMipBiasMin.GetValueOnAnyThread()), -4.0f, 4.0f);

	// Quantize to discrete values between -4.0f and 4.0f (range of 8.0f), since each value creates a unique sampler state
	const int32 MipBiasQuantization = CVarAutomaticViewMipBiasQuantization.GetValueOnAnyThread();
	if (MipBiasQuantization > 0)
	{
		// Divide the 8.0f range by the number of desired steps to get the step size
		const float QuantizationStepSize = 8.0f / ((float)MipBiasQuantization);
		MipBias = FMath::CeilToFloat(MipBias / QuantizationStepSize) * QuantizationStepSize;
	}

	return MipBias;
}

void FSceneRenderer::PrepareViewStateForVisibility(const FSceneTexturesConfig& SceneTexturesConfig)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(PrepareViewStateForVisibility);

#if UE_BUILD_SHIPPING
	const bool bFreezeTemporalHistories = false;
	const bool bFreezeTemporalSequences = false;
#else
	bool bFreezeTemporalHistories = CVarFreezeTemporalHistories.GetValueOnRenderThread() != 0;

	static int32 CurrentFreezeTemporalHistoriesProgress = 0;
	if (CurrentFreezeTemporalHistoriesProgress != CVarFreezeTemporalHistoriesProgress.GetValueOnRenderThread())
	{
		bFreezeTemporalHistories = false;
		CurrentFreezeTemporalHistoriesProgress = CVarFreezeTemporalHistoriesProgress.GetValueOnRenderThread();
	}

	bool bFreezeTemporalSequences = bFreezeTemporalHistories || CVarFreezeTemporalSequences.GetValueOnRenderThread() != 0;
#endif

	// Setup motion blur parameters (also check for camera movement thresholds)
	for(int32 ViewIndex = 0;ViewIndex < AllViews.Num();ViewIndex++)
	{
		FViewInfo& View = *AllViews[ViewIndex];
		FSceneViewState* ViewState = View.ViewState;

#if DO_CHECK || USING_CODE_ANALYSIS
		check(View.VerifyMembersChecks());
#endif

		// Setup global dither fade in and fade out uniform buffers.
		{
			FDitherUniformShaderParameters DitherUniformShaderParameters;
			DitherUniformShaderParameters.LODFactor = View.GetTemporalLODTransition();
			View.DitherFadeOutUniformBuffer = FDitherUniformBufferRef::CreateUniformBufferImmediate(DitherUniformShaderParameters, UniformBuffer_SingleFrame);

			DitherUniformShaderParameters.LODFactor = View.GetTemporalLODTransition() - 1.0f;
			View.DitherFadeInUniformBuffer = FDitherUniformBufferRef::CreateUniformBufferImmediate(DitherUniformShaderParameters, UniformBuffer_SingleFrame);
		}

		// Once per render increment the occlusion frame counter.
		if (ViewState)
		{
			ViewState->OcclusionFrameCounter++;
		}

		// HighResScreenshot should get best results so we don't do the occlusion optimization based on the former frame
		extern bool GIsHighResScreenshot;
		const bool bIsHitTesting = ViewFamily.EngineShowFlags.As<FEditorShowFlags>().HitProxies;
		// Don't test occlusion queries in collision viewmode as they can be bigger then the rendering bounds.
		const bool bCollisionView = ViewFamily.EngineShowFlags.As<FViewModeShowFlags>().CollisionVisibility || ViewFamily.EngineShowFlags.As<FViewModeShowFlags>().CollisionPawn;
		const bool bDoOcclusionQueries = DoOcclusionQueries(ViewFamily);
		if (GIsHighResScreenshot || !bDoOcclusionQueries || bIsHitTesting || bCollisionView)
		{
			View.bDisableQuerySubmissions = true;
			View.bIgnoreExistingQueries = true;
			if (ViewState && !bDoOcclusionQueries)
			{
				// If occlusion queries are disabled, make sure occlusion history is cleared
				ViewState->Occlusion.PrimitiveOcclusionHistorySet.Reset();
				ViewState->OcclusionFeedback.AdvanceFrame(ViewState->OcclusionFrameCounter);
			}
		}

		// set up the screen area for occlusion
		{
			float OcclusionPixelMultiplier = 1.0f;
			if (UseDownsampledOcclusionQueries())
			{
				OcclusionPixelMultiplier = 1.0f / static_cast<float>(FMath::Square(SceneTexturesConfig.SmallDepthDownsampleFactor));
			}
			float NumPossiblePixels = static_cast<float>(View.ViewRect.Width() * View.ViewRect.Height()) * OcclusionPixelMultiplier;
			View.OneOverNumPossiblePixels = NumPossiblePixels > 0.0 ? 1.0f / NumPossiblePixels : 0.0f;
		}

		// Still need no jitter to be set for temporal feedback on SSR (it is enabled even when temporal AA is off).
		check(View.TemporalJitterPixels.X == 0.0f);
		check(View.TemporalJitterPixels.Y == 0.0f);
		
		// Cache the projection matrix b		
		// Cache the projection matrix before AA is applied
		View.ViewMatrices.SaveProjectionNoAAMatrix();

		if (ViewState)
		{
			check(View.bStatePrevViewInfoIsReadOnly);
			View.bStatePrevViewInfoIsReadOnly = ViewFamily.bWorldIsPaused || ViewFamily.EngineShowFlags.As<FEditorShowFlags>().HitProxies || bFreezeTemporalHistories;

			ViewState->SetupDistanceFieldTemporalOffset(ViewFamily);

			if (!View.bStatePrevViewInfoIsReadOnly && !bFreezeTemporalSequences)
			{
				ViewState->FrameIndex++;
			}

			if (View.OverrideFrameIndexValue.IsSet())
			{
				ViewState->FrameIndex = View.OverrideFrameIndexValue.GetValue();
			}

			if (View.OverrideOutputFrameIndexValue.IsSet())
			{
				ViewState->OutputFrameIndex = View.OverrideOutputFrameIndexValue.GetValue();
			}
			else
			{
				// If the output frame index isn't being overwritten then we keep it in sync with
				// FrameIndex so that downstream systems are unchanged.
				ViewState->OutputFrameIndex = ViewState->FrameIndex;
			}
		}
		
		// Subpixel jitter for temporal AA
		int32 CVarTemporalAASamplesValue = CVarTemporalAASamples.GetValueOnRenderThread();
		const bool bShouldScaleTemporalAASampleCount = (CVarTemporalAAScaleSamples.GetValueOnRenderThread() != 0);

		// Custom render passes support sharing temporal state with the main view
		FViewInfo& TemporalSourceView = View.TemporalSourceView ? *View.TemporalSourceView : View;
		FSceneViewState* TemporalViewState = TemporalSourceView.ViewState;

		EMainTAAPassConfig TAAConfig = GetMainTAAPassConfig(TemporalSourceView);

		bool bTemporalUpsampling = TemporalSourceView.PrimaryScreenPercentageMethod == EPrimaryScreenPercentageMethod::TemporalUpscale;
		
		// Apply a sub pixel offset to the view.
		if (IsTemporalAccumulationBasedMethod(TemporalSourceView.AntiAliasingMethod) && TemporalViewState && (CVarTemporalAASamplesValue > 0 || bTemporalUpsampling) && TemporalSourceView.bAllowTemporalJitter)
		{
			float EffectivePrimaryResolutionFraction = float(View.ViewRect.Width()) / float(TemporalSourceView.GetSecondaryViewRectSize().X);

			// Compute number of TAA samples.
			int32 TemporalAASamples;
			{
				if (TAAConfig == EMainTAAPassConfig::TSR)
				{
					// Force the number of AA sample to make sure the quality doesn't get
					// compromised by previously set settings for Gen4 TAA
					TemporalAASamples = 8;
				}
				else
				{
					TemporalAASamples = FMath::Clamp(CVarTemporalAASamplesValue, 1, 255);
				}

				if (bTemporalUpsampling && bShouldScaleTemporalAASampleCount)
				{
					// When doing TAA upsample with screen percentage < 100%, we need extra temporal samples to have a
					// constant temporal sample density for final output pixels to avoid output pixel aligned converging issues.
					TemporalAASamples = FMath::RoundToInt(float(TemporalAASamples) * FMath::Max(1.f, 1.f / (EffectivePrimaryResolutionFraction * EffectivePrimaryResolutionFraction)));
				}
				else if (CVarTemporalAASamplesValue == 5)
				{
					TemporalAASamples = 4;
				}

				// Use immediately higher prime number to break up coherence between the TAA jitter sequence and any
				// other random signal that are power of two of View.StateFrameIndex
				if (TAAConfig == EMainTAAPassConfig::TSR)
				{
					static const uint8 kFirstPrimeNumbers[] = {
						2, 3, 5, 7, 11, 13, 17, 19, 23, 29, 31, 37, 41, 43, 47, 53, 59, 61, 67, 71, 73, 79, 83, 89, 97,
						101, 103, 107, 109, 113, 127, 131, 137, 139, 149, 151, 157, 163, 167, 173, 179, 181, 191, 193, 197, 199,
						211, 223, 227, 229, 233, 239, 241, 251,
					};

					for (int32 PrimeNumberId = FMath::Max(4, (TemporalAASamples - 1) / 5); PrimeNumberId < UE_ARRAY_COUNT(kFirstPrimeNumbers); PrimeNumberId++)
					{
						if (int32(kFirstPrimeNumbers[PrimeNumberId]) >= TemporalAASamples)
						{
							TemporalAASamples = int32(kFirstPrimeNumbers[PrimeNumberId]);
							break;
						}
					}
				}
			}

			// Compute the new sample index in the temporal sequence.
			int32 TemporalSampleIndex;
			if (View.TemporalSourceView)
			{
				// Where a TemporalSourceView is specified, the temporal sample index is pulled directly from the source view's state, and not incremented,
				// assuming the	source view already will have updated that.
				TemporalSampleIndex = TemporalViewState->TemporalAASampleIndex;
			}
			else
			{
				TemporalSampleIndex = TemporalViewState->TemporalAASampleIndex + 1;
				if (TemporalSampleIndex >= TemporalAASamples || View.bCameraCut)
				{
					TemporalSampleIndex = 0;
				}

				#if !UE_BUILD_SHIPPING
				if (CVarTAADebugOverrideTemporalIndex.GetValueOnRenderThread() >= 0)
				{
					TemporalSampleIndex = CVarTAADebugOverrideTemporalIndex.GetValueOnRenderThread();
				}
				#endif

				// Updates view state.
				if (!View.bStatePrevViewInfoIsReadOnly && !bFreezeTemporalSequences)
				{
					TemporalViewState->TemporalAASampleIndex = TemporalSampleIndex;
				}
			}

			// Choose sub pixel sample coordinate in the temporal sequence.
			float SampleX = 0.0f, SampleY = 0.0f;
			if (TemporalSourceView.PrimaryScreenPercentageMethod == EPrimaryScreenPercentageMethod::TemporalUpscale)
			{
				// Uniformly distribute temporal jittering in [-.5; .5], because there is no longer any alignement of input and output pixels.
				SampleX = Halton(TemporalSampleIndex + 1, 2) - 0.5f;
				SampleY = Halton(TemporalSampleIndex + 1, 3) - 0.5f;

				// Adjust Automatic View Mip Bias
				View.MaterialTextureMipBias = ComputeAutomaticViewMipBias(EffectivePrimaryResolutionFraction);
			}
			else if( CVarTemporalAASamplesValue == 2 )
			{
				// 2xMSAA
				// Pattern docs: http://msdn.microsoft.com/en-us/library/windows/desktop/ff476218(v=vs.85).aspx
				//   N.
				//   .S
				float SamplesX[] = { -4.0f/16.0f, 4.0/16.0f };
				float SamplesY[] = { -4.0f/16.0f, 4.0/16.0f };
				check(TemporalAASamples == UE_ARRAY_COUNT(SamplesX));
				SampleX = SamplesX[ TemporalSampleIndex ];
				SampleY = SamplesY[ TemporalSampleIndex ];
			}
			else if( CVarTemporalAASamplesValue == 3 )
			{
				// 3xMSAA
				//   A..
				//   ..B
				//   .C.
				// Rolling circle pattern (A,B,C).
				float SamplesX[] = { -2.0f/3.0f,  2.0f/3.0f,  0.0f/3.0f };
				float SamplesY[] = { -2.0f/3.0f,  0.0f/3.0f,  2.0f/3.0f };
				check(TemporalAASamples == UE_ARRAY_COUNT(SamplesX));
				SampleX = SamplesX[ TemporalSampleIndex ];
				SampleY = SamplesY[ TemporalSampleIndex ];
			}
			else if( CVarTemporalAASamplesValue == 4 )
			{
				// 4xMSAA
				// Pattern docs: http://msdn.microsoft.com/en-us/library/windows/desktop/ff476218(v=vs.85).aspx
				//   .N..
				//   ...E
				//   W...
				//   ..S.
				// Rolling circle pattern (N,E,S,W).
				float SamplesX[] = { -2.0f/16.0f,  6.0/16.0f, 2.0/16.0f, -6.0/16.0f };
				float SamplesY[] = { -6.0f/16.0f, -2.0/16.0f, 6.0/16.0f,  2.0/16.0f };
				check(TemporalAASamples == UE_ARRAY_COUNT(SamplesX));
				SampleX = SamplesX[ TemporalSampleIndex ];
				SampleY = SamplesY[ TemporalSampleIndex ];
			}
			else if( CVarTemporalAASamplesValue == 5 )
			{
				// Compressed 4 sample pattern on same vertical and horizontal line (less temporal flicker).
				// Compressed 1/2 works better than correct 2/3 (reduced temporal flicker).
				//   . N .
				//   W . E
				//   . S .
				// Rolling circle pattern (N,E,S,W).
				float SamplesX[] = {  0.0f/2.0f,  1.0/2.0f,  0.0/2.0f, -1.0/2.0f };
				float SamplesY[] = { -1.0f/2.0f,  0.0/2.0f,  1.0/2.0f,  0.0/2.0f };
				check(TemporalAASamples == UE_ARRAY_COUNT(SamplesX));
				SampleX = SamplesX[ TemporalSampleIndex ];
				SampleY = SamplesY[ TemporalSampleIndex ];
			}
			else if(View.IsPerspectiveProjection())
			{
				float u1 = Halton( TemporalSampleIndex + 1, 2 );
				float u2 = Halton( TemporalSampleIndex + 1, 3 );

				// Generates samples in normal distribution
				// exp( x^2 / Sigma^2 )
					
				static auto CVar = IConsoleManager::Get().FindConsoleVariable(TEXT("r.TemporalAAFilterSize"));
				float FilterSize = CVar->GetFloat();

				// Scale distribution to set non-unit variance
				// Variance = Sigma^2
				float Sigma = 0.47f * FilterSize;

				// Window to [-0.5, 0.5] output
				// Without windowing we could generate samples far away on the infinite tails.
				float OutWindow = 0.5f;
				float InWindow = FMath::Exp( -0.5 * FMath::Square( OutWindow / Sigma ) );
					
				// Box-Muller transform
				float Theta = 2.0f * PI * u2;
				float r = Sigma * FMath::Sqrt( -2.0f * FMath::Loge( (1.0f - u1) * InWindow + u1 ) );
					
				SampleX = r * FMath::Cos( Theta );
				SampleY = r * FMath::Sin( Theta );
			}

			if (CVarInvertTemporalJitterX.GetValueOnRenderThread() != 0)
			{
				SampleX = -SampleX;
			}

			if (CVarInvertTemporalJitterY.GetValueOnRenderThread() != 0)
			{
				SampleY = -SampleY;
			}

			View.TemporalJitterSequenceLength = TemporalAASamples;
			View.TemporalJitterIndex = TemporalSampleIndex;
			View.TemporalJitterPixels.X = SampleX;
			View.TemporalJitterPixels.Y = SampleY;

			View.ViewMatrices.HackAddTemporalAAProjectionJitter(FVector2D(SampleX * 2.0f / View.ViewRect.Width(), SampleY * -2.0f / View.ViewRect.Height()));
		}
	}
}

void FSceneRenderer::PrepareViewStatePrevFrameViewInfo()
{
#if RHI_RAYTRACING
	// Read once so all views see the same value; other view families may lag a frame behind, which only matters for interactive rendering.
	FPathTracingSceneExtension& PathTracingExtension = Scene->GetExtension<FPathTracingSceneExtension>();
	const uint32 PathTracingInvalidationCounter = PathTracingExtension.GetInvalidationCounter();
#endif

	for (int32 ViewIndex = 0; ViewIndex < AllViews.Num(); ViewIndex++)
	{
		FViewInfo& View = *AllViews[ViewIndex];
		FSceneViewState* ViewState = View.ViewState;

#if DO_CHECK || USING_CODE_ANALYSIS
		check(View.VerifyMembersChecks());
#endif

		// Setup a new FPreviousViewInfo from current frame infos.
		FPreviousViewInfo NewPrevViewInfo;
		{
			NewPrevViewInfo.ViewRect = View.ViewRect;
			NewPrevViewInfo.ViewMatrices = View.ViewMatrices;
		}

		if ( ViewState )
		{
			// update previous frame matrices in case world origin was rebased on this frame
			if (!View.OriginOffsetThisFrame.IsZero())
			{
				ViewState->PrevFrameViewInfo.ViewMatrices.ApplyWorldOffset(View.OriginOffsetThisFrame);
			}

			// determine if we are initializing or we should reset the persistent state
			const float DeltaTime = View.Family->Time.GetRealTimeSeconds() - ViewState->GetLastRenderTime();
			const bool bFirstFrameOrTimeWasReset = DeltaTime < -0.0001f || ViewState->GetLastRenderTime() < 0.0001f;
			const bool bIsLargeCameraMovement = View.IsLargeCameraMovement(
				ViewState->PrevFrameViewInfo.ViewMatrices.GetWorldToView(),
				ViewState->PrevFrameViewInfo.ViewMatrices.GetViewOrigin(),
				75.0f, GCameraCutTranslationThreshold);
			const bool bResetCamera = (bFirstFrameOrTimeWasReset || View.bCameraCut || bIsLargeCameraMovement || View.bForceCameraVisibilityReset);
			
#if RHI_RAYTRACING
			PathTracingExtension.UpdateViewState(View, *ViewState, PathTracingInvalidationCounter);
#endif

			if (bResetCamera)
			{
				View.PrevViewInfo = NewPrevViewInfo;

				// PT: If the motion blur shader is the last shader in the post-processing chain then it is the one that is
				//     adjusting for the viewport offset.  So it is always required and we can't just disable the work the
				//     shader does.  The correct fix would be to disable the effect when we don't need it and to properly mark
				//     the uber-postprocessing effect as the last effect in the chain.

				View.bPrevTransformsReset = true;
			}
			else
			{
				View.PrevViewInfo = ViewState->PrevFrameViewInfo;
			}

			// Replace previous view info of the view state with this frame, clearing out references over render target.
			if (!View.bStatePrevViewInfoIsReadOnly)
			{
				ViewState->PrevFrameViewInfo = NewPrevViewInfo;
			}

			// If the view has a previous view transform, then overwrite the previous view info for the _current_ frame.
			if (View.PreviousViewTransform.IsSet())
			{
				// Note that we must ensure this transform ends up in ViewState->PrevFrameViewInfo else it will be used to calculate the next frame's motion vectors as well
				View.PrevViewInfo.ViewMatrices.UpdateViewMatrix(View.PreviousViewTransform->GetTranslation(), View.PreviousViewTransform->GetRotation().Rotator());
			}

			// detect conditions where we should reset occlusion queries
			if (bFirstFrameOrTimeWasReset || 
				ViewState->GetLastRenderTime() + GEngine->PrimitiveProbablyVisibleTime < View.Family->Time.GetRealTimeSeconds() ||
				View.bCameraCut ||
				View.bForceCameraVisibilityReset ||
				View.IsLargeCameraMovement(
				    FMatrix(ViewState->PrevViewMatrixForOcclusionQuery), 
				    ViewState->PrevViewOriginForOcclusionQuery, 
				    GEngine->CameraRotationThreshold, GEngine->CameraTranslationThreshold))
			{
				View.bIgnoreExistingQueries = true;
				View.bDisableDistanceBasedFadeTransitions = true;
			}

			// Turn on/off round-robin occlusion querying in the ViewState
			static const auto CVarRROCC = IConsoleManager::Get().FindTConsoleVariableDataInt(TEXT("vr.RoundRobinOcclusion"));
			const bool bEnableRoundRobin = CVarRROCC ? (CVarRROCC->GetValueOnAnyThread() != false) : false;
			if (bEnableRoundRobin != ViewState->IsRoundRobinEnabled())
			{
				ViewState->UpdateRoundRobin(bEnableRoundRobin);
				View.bIgnoreExistingQueries = true;
			}

			ViewState->PrevViewMatrixForOcclusionQuery = FMatrix44f(View.ViewMatrices.GetWorldToView());	// LWC_TODO: Precision loss
			ViewState->PrevViewOriginForOcclusionQuery = View.ViewMatrices.GetViewOrigin();

			// we don't use DeltaTime as it can be 0 (in editor) and is computed by subtracting floats (loses precision over time)
			// Clamp DeltaWorldTime to reasonable values for the purposes of motion blur, things like TimeDilation can make it very small
			// Offline renders always control the timestep for the view and always need the timescales calculated.
			if (!ViewFamily.bWorldIsPaused || View.bIsOfflineRender)
			{
				View.UpdateMotionBlurTimeScale();
			}

			ViewState->PrevFrameNumber = ViewState->PendingPrevFrameNumber;
			ViewState->PendingPrevFrameNumber = View.Family->FrameNumber;

			// This finishes the update of view state
			ViewState->UpdateLastRenderTime(*View.Family);

			View.UpdateTemporalLODTransition();
		}
		else
		{
			// Without a viewstate, we just assume that camera has not moved.
			View.PrevViewInfo = NewPrevViewInfo;
		}
	}
}

// Engine owns the LOD tuning cvars; the renderer only reads this one.
static float GetLODTemporalLag()
{
	static const auto CVar = IConsoleManager::Get().FindTConsoleVariableDataFloat(TEXT("lod.TemporalLag"));
	return CVar ? CVar->GetValueOnRenderThread() : 0.5f;
}

void FViewInfo::UpdateTemporalLODTransition()
{
	if (!ViewState)
	{
		return;
	}

#if !(UE_BUILD_SHIPPING || UE_BUILD_TEST)
	if (ViewState->bIsFrozen)
	{
		return;
	}
#endif

	const float CurrentTime = (float)ViewState->GetLastRenderTime();
	FTemporalLODState& LODState = ViewState->TemporalLODState;

	bool bOk = false;
	if (!bDisableDistanceBasedFadeTransitions)
	{
		bOk = true;
		LODState.TemporalLODLag = GetLODTemporalLag();
		if (LODState.TemporalLODTime[1] < CurrentTime - LODState.TemporalLODLag)
		{
			if (LODState.TemporalLODTime[0] < LODState.TemporalLODTime[1])
			{
				LODState.TemporalLODViewOrigin[0] = LODState.TemporalLODViewOrigin[1];
				LODState.TemporalLODTime[0] = LODState.TemporalLODTime[1];
			}
			LODState.TemporalLODViewOrigin[1] = ViewMatrices.GetViewOrigin();
			LODState.TemporalLODTime[1] = CurrentTime;
			if (LODState.TemporalLODTime[1] <= LODState.TemporalLODTime[0])
			{
				bOk = false; // we are paused or something or otherwise didn't get a good sample
			}
		}
	}

	if (!bOk)
	{
		const FVector ViewOrigin = ViewMatrices.GetViewOrigin();
		LODState.TemporalLODViewOrigin[0] = ViewOrigin;
		LODState.TemporalLODViewOrigin[1] = ViewOrigin;
		LODState.TemporalLODTime[0] = CurrentTime;
		LODState.TemporalLODTime[1] = CurrentTime;
		LODState.TemporalLODLag = 0.0f;
	}
}

void FViewInfo::UpdateMotionBlurTimeScale()
{
	if (!ViewState)
	{
		return;
	}

	const int32 MotionBlurTargetFPS = FinalPostProcessSettings.MotionBlurTargetFPS;

	// Ensure we can divide by the Delta Time later without a divide by zero.
	float DeltaRealTime = FMath::Max(Family->Time.GetDeltaRealTimeSeconds(), SMALL_NUMBER);

	// Track the current FPS by using an exponential moving average of the current delta time.
	if (MotionBlurTargetFPS <= 0)
	{
#if WITH_EDITOR
		// Keep motion vector lengths stable for paused sequencer frames.
		if (SequencerState == ESS_Paused)
		{
			// Reset the moving average to the current delta time.
			ViewState->MotionBlurTargetDeltaTime = DeltaRealTime;
		}
		else
#endif
		{
			// Smooth the target delta time using a moving average.
			ViewState->MotionBlurTargetDeltaTime = FMath::Lerp(ViewState->MotionBlurTargetDeltaTime, DeltaRealTime, 0.1f);
		}
	}
	else // Track a fixed target FPS.
	{
#if WITH_EDITOR
		// Keep motion vector lengths stable for paused sequencer frames. Assumes a 60 FPS tick.
		// Tuned for content compatibility with existing content when target is the default 30 FPS.
		if (SequencerState == ESS_Paused)
		{
			DeltaRealTime = 1.0f / 60.0f;
		}
#endif

		ViewState->MotionBlurTargetDeltaTime = 1.0f / static_cast<float>(MotionBlurTargetFPS);
	}

	ViewState->MotionBlurTimeScale = ViewState->MotionBlurTargetDeltaTime / DeltaRealTime;
}

void FDeferredShadingSceneRenderer::ComputeLightVisibility()
{
	FSceneRenderer::ComputeLightVisibility();

	GetSceneExtensionRenderer<FCapsuleShadowSceneExtensionRenderer>().CreateIndirectCapsuleShadows();

	GetSceneExtensionRenderer<FHeightFogSceneRenderer>().SetupVolumetricFog();
}

void FSceneRenderer::ComputeLightVisibility()
{
	QUICK_SCOPE_CYCLE_COUNTER(STAT_PostVisibilityFrameSetup_Light_Visibility);

	VisibleLightInfos.AddDefaulted(Scene->LightSceneData.GetMaxId());

	for (int32 ViewIndex = 0; ViewIndex < Views.Num(); ViewIndex++)
	{
		FViewInfo& View = Views[ViewIndex];
		View.VisibleLightInfos.Empty(Scene->LightSceneData.GetMaxId());

		for (int32 LightIndex = 0; LightIndex < Scene->LightSceneData.GetMaxId(); LightIndex++)
		{
			new (View.VisibleLightInfos) FVisibleLightViewInfo();
		}
	}

	const bool bSetupMobileLightShafts = FeatureLevel <= ERHIFeatureLevel::ES3_1 && ShouldRenderLightShafts(ViewFamily);

	auto LightSceneInfosCompact = Scene->LightSceneData.LightSceneInfoCompact.GetReadView();
	// determine visibility of each light
	for (SceneData::FLightId SceneLightId : Scene->LightSceneData.GetIdView())
	{
		const FLightSceneInfoCompact& LightSceneInfoCompact = LightSceneInfosCompact[SceneLightId];
		const FLightSceneInfo* LightSceneInfo = LightSceneInfoCompact.LightSceneInfo;

		// view frustum cull lights in each view
		for(int32 ViewIndex = 0;ViewIndex < Views.Num();ViewIndex++)
		{		
			const FLightSceneProxy* Proxy = LightSceneInfo->Proxy;
			FViewInfo& View = Views[ViewIndex];
			FVisibleLightViewInfo& VisibleLightViewInfo = View.VisibleLightInfos[SceneLightId];
			// dir lights are always visible, and point/spot only if in the frustum
			if( Proxy->GetLightType() == LightType_Point ||
				Proxy->GetLightType() == LightType_Spot ||
				Proxy->GetLightType() == LightType_Rect )
			{
				const FSphere& BoundingSphere = Proxy->GetBoundingSphere();
				const bool bInViewFrustum = View.GetCullingFrustum().IntersectSphere(BoundingSphere.Center, BoundingSphere.W);

				if (View.IsPerspectiveProjection())
				{
					const float DistanceSquared = (BoundingSphere.Center - View.CullingOrigin).SizeSquared();
					const float ProxyMaxDistance = Proxy->GetMaxDrawDistance();
					const float ScaledMaxDistance = ProxyMaxDistance * GLightMaxDrawDistanceScale;
					const bool bDrawLight = (FMath::Square(FMath::Min(0.0002f, GMinScreenRadiusForLights / BoundingSphere.W) * View.LODDistanceFactor) * DistanceSquared < 1.0f)
												&& (ProxyMaxDistance <= 0.0 || DistanceSquared < FMath::Square(ScaledMaxDistance));
							
					VisibleLightViewInfo.bInViewFrustum = bDrawLight && bInViewFrustum;
					VisibleLightViewInfo.bInDrawRange = bDrawLight;
				}
				else
				{
					VisibleLightViewInfo.bInViewFrustum = bInViewFrustum;
					VisibleLightViewInfo.bInDrawRange = true;
				}
			}
			else
			{
				VisibleLightViewInfo.bInViewFrustum = true;
				VisibleLightViewInfo.bInDrawRange = true;
				// Setup single sun-shaft from direction lights for mobile.
				if (bSetupMobileLightShafts && LightSceneInfo->bEnableLightShaftBloom && ShouldRenderLightShaftsForLight(View, *LightSceneInfo->Proxy))
				{
					View.MobileLightShaft = GetMobileLightShaftInfo(View, *LightSceneInfo);
				}
			}

			// Draw shapes for reflection captures
			if( View.bIsReflectionCapture 
				&& VisibleLightViewInfo.bInViewFrustum
				&& Proxy->HasStaticLighting() 
				&& Proxy->GetLightType() != LightType_Directional )
			{
				FVector Origin = Proxy->GetOrigin();
				FVector ToLight = Origin - View.ViewMatrices.GetViewOrigin();
				float DistanceSqr = ToLight | ToLight;
				float Radius = Proxy->GetRadius();

				if( DistanceSqr < Radius * Radius )
				{
					View.VisibleReflectionCaptureLights.Emplace(Proxy);
				}
			}
		}
	}

	GetSceneExtensionRenderer<FHeightFogSceneRenderer>().InitFogConstants();
}

static void GatherReflectionCaptureLightMeshElements(TArrayView<FViewInfo> Views, FSceneRenderingBulkObjectAllocator& Allocator)
{
	const float CubemapSize = static_cast<float>(UReflectionCaptureComponent::GetReflectionCaptureSize());

	// view frustum cull lights in each view
	for (FViewInfo& View : Views)
	{
		for (const FLightSceneProxy* Proxy : View.VisibleReflectionCaptureLights)
		{
			FVector Origin = Proxy->GetOrigin();
			FVector ToLight = Origin - View.ViewMatrices.GetViewOrigin();
			float DistanceSqr = ToLight | ToLight;
			float Radius = Proxy->GetRadius();

			FLightRenderParameters LightParameters;
			Proxy->GetLightShaderParameters(LightParameters);

			// Force to be at least 0.75 pixels
			float Distance = FMath::Sqrt(DistanceSqr);
			float MinRadius = Distance * 0.75f / CubemapSize;
			LightParameters.SourceRadius = FMath::Max(MinRadius, LightParameters.SourceRadius);

			// Snap to cubemap pixel center to reduce aliasing
			FVector Scale = ToLight.GetAbs();
			int32 MaxComponent = Scale.X > Scale.Y ? (Scale.X > Scale.Z ? 0 : 2) : (Scale.Y > Scale.Z ? 1 : 2);
			for (int32 k = 1; k < 3; k++)
			{
				float Projected = ToLight[(MaxComponent + k) % 3] / Scale[MaxComponent];
				float Quantized = (FMath::RoundToFloat(Projected * (0.5f * CubemapSize) - 0.5f) + 0.5f) / (0.5f * CubemapSize);
				ToLight[(MaxComponent + k) % 3] = Quantized * Scale[MaxComponent];
			}
			Origin = ToLight + View.ViewMatrices.GetViewOrigin();

			FLinearColor Color(LightParameters.Color.R, LightParameters.Color.G, LightParameters.Color.B, LightParameters.FalloffExponent);
			const bool bIsRectLight = Proxy->IsRectLight();
			if (!bIsRectLight)
			{
				const float SphereArea = (4.0f * PI) * FMath::Square(LightParameters.SourceRadius);
				const float CylinderArea = (2.0f * PI) * LightParameters.SourceRadius * LightParameters.SourceLength;
				const float SurfaceArea = SphereArea + CylinderArea;
				Color *= 4.0f / SurfaceArea;
			}

			if (Proxy->IsInverseSquared())
			{
				float LightRadiusMask = FMath::Square(1.0f - FMath::Square(DistanceSqr * FMath::Square(LightParameters.InvRadius)));
				Color.A = LightRadiusMask;
			}
			else
			{
				// Remove inverse square falloff
				Color *= DistanceSqr + 1.0f;

				// Apply falloff
				Color.A = FMath::Pow(1.0f - DistanceSqr * FMath::Square(LightParameters.InvRadius), LightParameters.FalloffExponent);
			}

			// Spot falloff
			FVector L = ToLight.GetSafeNormal();
			Color.A *= FMath::Square(FMath::Clamp(((L | (FVector)LightParameters.Direction) - LightParameters.SpotAngles.X) * LightParameters.SpotAngles.Y, 0.0f, 1.0f));

			Color.A *= LightParameters.SpecularScale;

			// Rect is one sided
			if (bIsRectLight && (L | (FVector)LightParameters.Direction) < 0.0f)
				continue;

			const UTexture* SurfaceTexture = nullptr;
			if (bIsRectLight)
			{
				const FRectLightSceneProxy* RectLightProxy = (const FRectLightSceneProxy*)Proxy;
				SurfaceTexture = RectLightProxy->SourceTextureHandle.ResolveTexture();
			}

			FMaterialRenderProxy* ColoredMeshInstance = nullptr;
			if (SurfaceTexture)
			{
				ColoredMeshInstance = Allocator.Create<FColoredTexturedMaterialRenderProxy>(GEngine->EmissiveMeshMaterial->GetRenderProxy(), Color, NAME_Color, SurfaceTexture, NAME_LinearColor);
			}
			else
			{
				ColoredMeshInstance = Allocator.Create<FColoredMaterialRenderProxy>(GEngine->EmissiveMeshMaterial->GetRenderProxy(), Color, NAME_Color);
			}

			FMatrix LightToWorld = Proxy->GetLightToWorld();
			LightToWorld.RemoveScaling();

			FViewElementPDI LightPDI(&View, NULL, &View.DynamicPrimitiveCollector);

			if (bIsRectLight)
			{
				DrawBox(&LightPDI, LightToWorld, FVector(0.0f, LightParameters.SourceRadius, LightParameters.SourceLength), ColoredMeshInstance, SDPG_World);
			}
			else if (LightParameters.SourceLength > 0.0f)
			{
				DrawSphere(&LightPDI, Origin + 0.5f * LightParameters.SourceLength * LightToWorld.GetUnitAxis(EAxis::Z), FRotator::ZeroRotator, LightParameters.SourceRadius * FVector::OneVector, 36, 24, ColoredMeshInstance, SDPG_World);
				DrawSphere(&LightPDI, Origin - 0.5f * LightParameters.SourceLength * LightToWorld.GetUnitAxis(EAxis::Z), FRotator::ZeroRotator, LightParameters.SourceRadius * FVector::OneVector, 36, 24, ColoredMeshInstance, SDPG_World);
				DrawCylinder(&LightPDI, Origin, LightToWorld.GetUnitAxis(EAxis::X), LightToWorld.GetUnitAxis(EAxis::Y), LightToWorld.GetUnitAxis(EAxis::Z), LightParameters.SourceRadius, 0.5f * LightParameters.SourceLength, 36, ColoredMeshInstance, SDPG_World);
			}
			else
			{
				DrawSphere(&LightPDI, Origin, FRotator::ZeroRotator, LightParameters.SourceRadius * FVector::OneVector, 36, 24, ColoredMeshInstance, SDPG_World);
			}
		}

		View.VisibleReflectionCaptureLights.Empty();
	}
}

void FSceneRenderer::PostVisibilityFrameSetup(FILCUpdatePrimTaskData*& OutILCTaskData)
{
	if (GetRendererOutput() != ERendererOutput::FinalSceneColor)
	{
		return;
	}

	QUICK_SCOPE_CYCLE_COUNTER(STAT_PostVisibilityFrameSetup);

	{
		QUICK_SCOPE_CYCLE_COUNTER(STAT_PostVisibilityFrameSetup_Sort);
		for (int32 ViewIndex = 0; ViewIndex < Views.Num(); ViewIndex++)
		{		
			FViewInfo& View = Views[ViewIndex];

			if (FSceneViewState* ViewState = GetSceneViewState(View))
			{
				ViewState->TrimHistoryRenderTargets(Scene);
			}
		}
	}

	GatherReflectionCaptureLightMeshElements(Views, Allocator);

	FIndirectLightingSceneExtension* IndirectLightingExtension = Scene->GetExtensionPtr<FIndirectLightingSceneExtension>();
	if (IndirectLightingExtension && ViewFamily.EngineShowFlags.As<FEditorShowFlags>().HitProxies == 0 && IndirectLightingExtension->HasPrecomputedLightVolumes()
		&& GILCUpdatePrimTaskEnabled && FPlatformProcess::SupportsMultithreading())
	{
		OutILCTaskData = Allocator.Create<FILCUpdatePrimTaskData>();
		IndirectLightingExtension->StartUpdateCachePrimitivesTask(*this, true, *OutILCTaskData);
	}
}

uint32 GetShadowQuality();
void UpdateHairResources(FRDGBuilder& GraphBuilder, const FViewInfo& View);

/** 
* Performs once per frame setup prior to visibility determination.
*/
void FDeferredShadingSceneRenderer::PreVisibilityFrameSetup(FRDGBuilder& GraphBuilder)
{
	

	FSceneRenderer::PreVisibilityFrameSetup(GraphBuilder);
}

/**
 * Initialize scene's views.
 * Check visibility, build visible mesh commands, etc.
 */
void FDeferredShadingSceneRenderer::BeginInitViews(
	FRDGBuilder& GraphBuilder,
	const FSceneTexturesConfig& SceneTexturesConfig,
	FInstanceCullingManager& InstanceCullingManager,
	FInitViewTaskDatas& TaskDatas)
{
	SCOPED_NAMED_EVENT(FDeferredShadingSceneRenderer_InitViews, FColor::Emerald);
	SCOPE_CYCLE_COUNTER(STAT_InitViewsTime);
	RDG_CSV_STAT_EXCLUSIVE_SCOPE(GraphBuilder, InitViews_Scene);

	const bool bRendererOutputFinalSceneColor = (GetRendererOutput() == ERendererOutput::FinalSceneColor);

	PreVisibilityFrameSetup(GraphBuilder);

	{
		// This is to init the ViewUniformBuffer before rendering for the Niagara compute shader.
		// This needs to run before ComputeViewVisibility() is called, but the views normally initialize the ViewUniformBuffer after that (at the end of this method).
		// Note: This MUST happen before we start to execute GDME tasks of any kind otherwise we will race with PostInitViews renderers!
		const bool bFXRequiresEarlyViewUniformBuffer = FXSystem && FXSystem->RequiresEarlyViewUniformBuffer();
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		if ((bFXRequiresEarlyViewUniformBuffer || OnEarlyViewUniformBufferCreated.IsBound()) && Views.IsValidIndex(0) && bRendererOutputFinalSceneColor)
		{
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
	}

	// Start processing dynamic mesh elements tasks early enough to overlap with shadows and GPU scene update.
	TaskDatas.VisibilityTaskData->StartGatherDynamicMeshElements();

#if RHI_RAYTRACING
	// Start processing dynamic ray tracing instances early enough to overlap with shadows and GPU scene update.
	if (TaskDatas.RayTracingGatherInstances != nullptr)
	{
		// Instanced skinned meshes publish their ray tracing views in the frame's skinning cache plan.
		RayTracing::AddGatherDynamicInstancesPrerequisite(*TaskDatas.RayTracingGatherInstances, UE::SkinningCache::GetPlanTask(GraphBuilder));

		// Skeletal mesh batches read which meshes still draw from the skinning cache.
		UE::Tasks::FTaskEvent SkinningRasterModeAccess(UE_SOURCE_LOCATION);
		Scene->GetExtension<FSkinningSceneExtension>().DeclareRasterModeReadAccess(SkinningRasterModeAccess);
		SkinningRasterModeAccess.Trigger();
		RayTracing::AddGatherDynamicInstancesPrerequisite(*TaskDatas.RayTracingGatherInstances, SkinningRasterModeAccess);
		RayTracing::BeginGatherDynamicRayTracingInstances(*TaskDatas.RayTracingGatherInstances);
	}
#endif

	// Attempt to launch dynamic shadow tasks early before finalizing visibility.
	if (bRendererOutputFinalSceneColor)
	{
		BeginInitDynamicShadows(GraphBuilder, TaskDatas, InstanceCullingManager);
	}

	FRHICommandListImmediate& RHICmdList = GraphBuilder.RHICmdList;

	if (Scene->InstanceCullingOcclusionQueryRenderer
		&& Scene->InstanceCullingOcclusionQueryRenderer->InstanceOcclusionQueryBuffer)
	{
		InstanceCullingManager.InstanceOcclusionQueryBuffer = GraphBuilder.RegisterExternalBuffer(Scene->InstanceCullingOcclusionQueryRenderer->InstanceOcclusionQueryBuffer);
		InstanceCullingManager.InstanceOcclusionQueryBufferFormat = Scene->InstanceCullingOcclusionQueryRenderer->InstanceOcclusionQueryBufferFormat;
	}

	GetSceneExtensionRenderer<FLumenSceneRenderer>().DrawSurfaceCachePDIVisualization(TaskDatas.LumenFrameTemporaries);

	// This must happen before we start initialising and using views.
	GetSceneExtensionRenderer<FReflectionEnvironmentSceneExtension::FRenderer>().UpdateSkyIrradianceBuffer(GraphBuilder);

	// Initialise Sky/View resources before the view global uniform buffer is built.
	if (ShouldRenderSkyAtmosphere(Scene, ViewFamily.EngineShowFlags))
	{
		GetSceneExtensionRenderer<FSkyAtmosphereSceneRenderer>().InitSkyAtmosphereForViews(RHICmdList, GraphBuilder);
	}

	{
		QUICK_SCOPE_CYCLE_COUNTER(STAT_InitViews_InitRHIResources);
		// initialize per-view uniform buffer. Do it from back to front because secondary stereo view follows its primary one, but primary needs to know the instanced's params
		for (int32 ViewIndex = Views.Num() - 1; ViewIndex >= 0; --ViewIndex)
		{
			FViewInfo& View = Views[ViewIndex];
			// Set the pre-exposure before initializing the constant buffers.
			View.UpdatePreExposure();

			// Initialize the view's RHI resources.
			UpdateHairResources(GraphBuilder, View);
			View.InitRHIResources();
		}

		for (FCustomRenderPassInfo& PassInfo : CustomRenderPassInfos)
		{
			for (FViewInfo& View : PassInfo.Views)
			{
				View.InitRHIResources();
			}
		}
	}

	TaskDatas.VisibilityTaskData->ProcessRenderThreadTasks();

	// Make a second attempt to launch shadow tasks it wasn't able to the first time due to visibility being deferred.
	if (bRendererOutputFinalSceneColor)
	{
		BeginInitDynamicShadows(GraphBuilder, TaskDatas, InstanceCullingManager);
	}

	PostVisibilityFrameSetup(TaskDatas.ILCUpdatePrim);
}

void FDeferredShadingSceneRenderer::EndInitViews(
	FRDGBuilder& GraphBuilder,
	FLumenSceneFrameTemporaries& FrameTemporaries,
	FInstanceCullingManager& InstanceCullingManager,
	FInitViewTaskDatas& TaskDatas)
{
	SCOPED_NAMED_EVENT(FDeferredShadingSceneRenderer_InitViewsAfterPrepass, FColor::Emerald);
	SCOPE_CYCLE_COUNTER(STAT_InitViewsPossiblyAfterPrepass);

	TaskDatas.VisibilityTaskData->Finish();

	// Trigger shadow GDME tasks after the main visibility tasks are synced. Projection stencil shadows reference the main view dynamic elements.
	BeginShadowGatherDynamicMeshElements(TaskDatas.DynamicShadows);

	FRHICommandListImmediate& RHICmdList = GraphBuilder.RHICmdList;

	if (FIndirectLightingSceneExtension* IndirectLightingExtension = Scene->GetExtensionPtr<FIndirectLightingSceneExtension>())
	{
		// If parallel ILC update is disabled, then process it in place.
		if (ViewFamily.EngineShowFlags.As<FEditorShowFlags>().HitProxies == 0
			&& IndirectLightingExtension->HasPrecomputedLightVolumes()
			&& !(GILCUpdatePrimTaskEnabled && FPlatformProcess::SupportsMultithreading()))
		{
			QUICK_SCOPE_CYCLE_COUNTER(STAT_PostVisibilityFrameSetup_IndirectLightingCache_Update);
			check(!TaskDatas.ILCUpdatePrim);
			IndirectLightingExtension->UpdateCache(RHICmdList, *this, true);
		}

		// If we kicked off ILC update via task, wait and finalize.
		if (TaskDatas.ILCUpdatePrim)
		{
			IndirectLightingExtension->FinalizeCacheUpdates(RHICmdList, *this, *TaskDatas.ILCUpdatePrim);
		}

		{
			QUICK_SCOPE_CYCLE_COUNTER(STAT_InitViews_UpdatePrimitiveIndirectLightingCacheBuffers);
			// Now that the indirect lighting cache is updated, we can update the primitive precomputed lighting buffers.
			IndirectLightingExtension->UpdatePrimitiveBuffers(RHICmdList, Views);
		}
	}

	Scene->GetExtension<FVolumetricLightmapSceneExtension>().TrimCPUInterpolationCache();

	GetSceneExtensionRenderer<FReflectionEnvironmentSceneExtension::FRenderer>().SetupSceneReflectionCaptureBuffer();

	if (IsForwardShadingEnabled(ShaderPlatform))
	{
		// Dynamic shadows are synced earlier when forward shading is enabled.
		FinishInitDynamicShadows(GraphBuilder, TaskDatas.DynamicShadows, InstanceCullingManager);
	}
}

float CalcStaticMeshLODScreenMultipleForRadius(const FMatrix& ProjMatrix, float ViewLODDistanceFactor)
{
	const float LODDistanceScale = GetCachedScalabilityCVars().StaticMeshLODDistanceScale * ViewLODDistanceFactor;
	// Note: to calculate the factor to use with the primitive/instance radius, we omit the 0.5 factor needed here that is used elswhere when used with the "size" AKA diameter of the object.
	const float ScreenMultiple = FMath::Max(ProjMatrix.M[0][0], ProjMatrix.M[1][1]) / LODDistanceScale;
	return ScreenMultiple;
}
