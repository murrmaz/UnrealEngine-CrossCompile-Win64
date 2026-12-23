// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Rendering/NaniteResources.h"
#include "ShowFlags/DebugShowFlags.h"
#include "ShowFlags/PrimitiveShowFlags.h"
#include "ShowFlags/ViewModeShowFlags.h"
#include "ShowFlags/VisualizeShowFlags.h"
#include "ShowFlags/EditorShowFlags.h"
#include "Algo/BinarySearch.h"
#include "DataDrivenShaderPlatformInfo.h"
#include "Engine/Engine.h"
#include "EngineLogs.h"
#include "EngineModule.h"
#include "HAL/LowLevelMemStats.h"
#include "Materials/MaterialInterfaceEngineData.h"
#include "RayTracingGeometryManagerInterface.h"
#include "Rendering/NaniteStreamingManager.h"
#include "Rendering/RayTracingWPO.h"
#include "Rendering/SkeletalMeshRenderData.h"
#include "Rendering/SkeletalMeshLODModel.h"
#include "Rendering/SkeletalMeshModel.h"
#include "Components/HierarchicalInstancedStaticMeshComponent.h"
#include "EngineUtils.h"
#include "Engine/MapBuildDataRegistry.h"
#include "Engine/InstancedStaticMesh.h"
#include "Engine/SkinnedAssetCommon.h"
#include "SkeletalRenderPublic.h"
#include "Materials/Material.h"
#include "Materials/MaterialRenderProxy.h"
#include "CommonRenderResources.h"
#include "DistanceFieldVolumeData.h"
#include "NaniteSceneProxy.h"
#include "NaniteVertexFactory.h"
#include "Rendering/NaniteResourcesHelper.h"
#include "Elements/SMInstance/SMInstanceElementData.h" // For SMInstanceElementDataUtil::SMInstanceElementsEnabled
#include "MaterialCachedData.h"
#include "MaterialDomain.h"
#include "MeshMaterialShader.h"
#include "PrimitiveSceneInfo.h"
#include "SceneInterface.h"
#include "StaticMeshComponentLODInfo.h"
#include "StaticMeshEngineData.h"
#include "Stats/StatsTrace.h"
#include "SkinningDefinitions.h"
#include "SkinningCacheRayTracingInstances.h"
#include "SkinningSceneExtensionProxy.h"
#include "MeshCardRepresentation.h"
#include "Engine/RendererSettings.h"
#include "Interfaces/ITargetPlatform.h"
#include "PSOPrecacheSettings.h"
#include "ShaderPlatformConfig.h"
#include "ShaderCompilerCore.h"
 
#include "ComponentRecreateRenderStateContext.h"
#include "StaticMeshSceneProxyDesc.h"
#include "InstancedStaticMeshSceneProxyDesc.h"
#include "SkinnedMeshSceneProxyDesc.h"
#include "GPUSkinCacheVisualizationData.h"
#include "VT/MeshPaintVirtualTexture.h"

#include "AnimationRuntime.h"

#include "MeshComponentDebugRendering.h"

#if WITH_EDITOR
#include "Rendering/StaticLightingSystemInterface.h"
#endif

#if !(UE_BUILD_SHIPPING || UE_BUILD_TEST)
#include "SkeletalDebugRendering.h"
#endif

#if WITH_EDITORONLY_DATA
#include "Nanite/NaniteMeshDataSection.h"
#include "UObject/Package.h"
#endif

#if NANITE_ENABLE_DEBUG_RENDERING
#include "PhysicsEngine/BodySetup.h"
#endif

#include "ShadowMap.h"
#include "UnrealEngine.h"
#include "Engine/World.h"
#include "GameFramework/WorldSettings.h"
#include "MaterialCache/MaterialCacheVirtualTexture.h"
#include "MaterialCache/MaterialCacheVirtualTextureDescriptor.h"
#include "ScenePrimitiveDataEngine.h"
#include "MaterialCache/MaterialCacheMaterial.h"

DEFINE_GPU_STAT(NaniteStreaming);
DEFINE_GPU_STAT(NaniteReadback);

DECLARE_LOG_CATEGORY_CLASS(LogNanite, Log, All);

static TAutoConsoleVariable<int32> CVarNaniteAllowMeshShaders(
	TEXT("r.Nanite.AllowMeshShaders"),
	1,
	TEXT("Whether to enable support for Nanite mesh shaders (if supported)"),
	ECVF_RenderThreadSafe | ECVF_ReadOnly);

static TAutoConsoleVariable<int32> CVarNaniteStripProgrammableClassicShadowsShaders(
	TEXT("r.Nanite.StripProgrammableClassicShadowsShaders"),
	0,
	TEXT("If 1, cooks don't compile the programmable Nanite raster shaders (masked, WPO, pixel depth offset, displacement) for depth-only passes without virtual shadow maps: classic shadow maps and r.Nanite.PrimeHZB.\n")
	TEXT("Use it on platforms that always use virtual shadow maps when Nanite is on. Ignored where virtual shadow maps are not supported. Editor shader maps keep these shaders.\n")
	TEXT("If Nanite is still used with non-VSM shadows or PrimeHZB, the default material is used, so masked and deforming materials cast solid, undeformed classic shadows."),
	ECVF_RenderThreadSafe | ECVF_ReadOnly);

static TAutoConsoleVariable<int32> CVarNaniteAllowSplineMeshes(
	TEXT("r.Nanite.AllowSplineMeshes"),
	1,
	TEXT("Whether to enable support for Nanite spline meshes"),
	ECVF_RenderThreadSafe | ECVF_ReadOnly);

static TAutoConsoleVariable<int32> CVarNaniteAllowSkinnedMeshes(
	TEXT("r.Nanite.AllowSkinnedMeshes"),
	1,
	TEXT("Whether to enable support for Nanite skinned meshes"),
	ECVF_RenderThreadSafe | ECVF_ReadOnly);

static TAutoConsoleVariable<int32> CVarNaniteFoliageEnabled(
	TEXT("r.Nanite.Foliage"),
	0,
	TEXT("Whether to enable support for Nanite Foliage"),
	ECVF_RenderThreadSafe | ECVF_ReadOnly);

static TAutoConsoleVariable<int32> CVarNaniteAllowAssemblies(
	TEXT("r.Nanite.AllowAssemblies"),
	0,
	TEXT("Whether to enable support for Nanite Assemblies"),
	ECVF_RenderThreadSafe | ECVF_ReadOnly);

static TAutoConsoleVariable<int32> CVarNaniteAllowVoxels(
	TEXT("r.Nanite.AllowVoxels"),
	0,
	TEXT("Whether to enable support for Nanite voxel rasterization"),
	ECVF_RenderThreadSafe | ECVF_ReadOnly);

static TAutoConsoleVariable<int32> CVarNaniteAllowCurves(
	TEXT("r.Nanite.AllowCurves"),
	0,
	TEXT("Whether to enable support for Nanite curve rasterization"),
	ECVF_RenderThreadSafe | ECVF_ReadOnly);

int32 GNaniteAllowMaskedMaterials = 1;
FAutoConsoleVariableRef CVarNaniteAllowMaskedMaterials(
	TEXT("r.Nanite.AllowMaskedMaterials"),
	GNaniteAllowMaskedMaterials,
	TEXT("Whether to allow meshes using masked materials to render using Nanite."),
	FConsoleVariableDelegate::CreateLambda([](IConsoleVariable* InVariable)
	{
		FGlobalComponentRecreateRenderStateContext Context;
	}),
	ECVF_RenderThreadSafe
);

int32 GNaniteAllowTranslucentMaterials = 0;
FAutoConsoleVariableRef CVarNaniteAllowTranslucentMaterials(
	TEXT("r.Nanite.AllowTranslucentMaterials"),
	GNaniteAllowTranslucentMaterials,
	TEXT("Whether to allow meshes using translucent materials to render using Nanite.\n")
	TEXT("Toggleable at runtime, unlike r.Nanite.AllowTranslucency, which must be enabled at startup for this to matter."),
	FConsoleVariableDelegate::CreateLambda([](IConsoleVariable* InVariable)
	{
		FGlobalComponentRecreateRenderStateContext Context;
	}),
	ECVF_RenderThreadSafe
);

static TAutoConsoleVariable<int32> CVarRayTracingNaniteProxyMeshes(
	TEXT("r.RayTracing.Geometry.NaniteProxies"),
	1,
	TEXT("Defines if Nanite proxy meshes are added to the ray tracing scene.\n")
	TEXT(" 0: raytracing cached MDCs for Nanite proxy meshes are not created.\n")
	TEXT(" 1: raytracing cached MDCs for Nanite proxy meshes are created and instances are added to the RayTracing scene (default).\n")
	TEXT(" 2: Nanite proxy meshes are runtime culled from the RayTracing scene, but keeps the cached state for fast toggling."),
	ECVF_RenderThreadSafe);

static TAutoConsoleVariable<int32> CVarRayTracingNaniteProxyMeshesLODBias(
	TEXT("r.RayTracing.Geometry.NaniteProxies.LODBias"),
	0,
	TEXT("Global LOD bias for Nanite proxy meshes in ray tracing."),
	FConsoleVariableDelegate::CreateLambda([](IConsoleVariable* InVariable)
		{
			// recreate proxies to invalidate CachedRayTracingInstance
			FGlobalComponentRecreateRenderStateContext Context;
		}),
	ECVF_RenderThreadSafe
);

static TAutoConsoleVariable<int32> CVarRayTracingNaniteSkinnedProxyMeshes(
	TEXT("r.RayTracing.Geometry.NaniteSkinnedProxies"),
	1,
	TEXT("Include Nanite skinned proxy meshes in ray tracing effects (default = 1 (Nanite proxy meshes enabled in ray tracing))"));

static int32 GNaniteRayTracingMode = 0;

static Nanite::ERayTracingMode ResolveNaniteRayTracingMode(int32 RequestedMode)
{
	const Nanite::ERayTracingMode Mode = (Nanite::ERayTracingMode)RequestedMode;
	if (Mode != Nanite::ERayTracingMode::Fallback && !FDataDrivenShaderPlatformInfo::GetSupportsNaniteRayTracing(GMaxRHIShaderPlatform))
	{
		return Nanite::ERayTracingMode::Fallback;
	}

	if (Mode == Nanite::ERayTracingMode::CLAS && !GRHIGlobals.RayTracing.SupportsClusterOps)
	{
		return Nanite::ERayTracingMode::Fallback;
	}

	return Mode;
}

// Game thread only. Reads the game thread value: the render thread copy is updated after change callbacks run.
static void WarnIfNaniteRayTracingModeUnsupported(int32 RequestedMode)
{
	// Setting the same unsupported value again runs the change callback again; warn once per value.
	static int32 LastWarnedMode = INDEX_NONE;

	const bool bUnsupported = ResolveNaniteRayTracingMode(RequestedMode) != (Nanite::ERayTracingMode)RequestedMode;
	if (bUnsupported && RequestedMode != LastWarnedMode)
	{
		if (!FDataDrivenShaderPlatformInfo::GetSupportsNaniteRayTracing(GMaxRHIShaderPlatform))
		{
			UE_LOGF(LogNanite, Warning, "Unable to use r.RayTracing.Nanite.Mode %d because the shader platform doesn't support Nanite ray tracing (bSupportsNaniteRayTracing).", RequestedMode);
		}
		else
		{
			UE_LOGF(LogNanite, Warning, "Unable to use ERayTracingMode::CLAS because device doesn't support ray tracing cluster operations.");
		}
	}

	LastWarnedMode = bUnsupported ? RequestedMode : INDEX_NONE;
}

static FAutoConsoleVariableRef CVarNaniteRayTracingMode(
	TEXT("r.RayTracing.Nanite.Mode"),
	GNaniteRayTracingMode,
	TEXT("0 - fallback mesh (default);\n")
	TEXT("1 - streamed out mesh;\n")
	TEXT("2 - use CLAS;"),
	FConsoleVariableDelegate::CreateLambda([](IConsoleVariable* InVariable)
		{
			// Ini values arrive before RHI init; GNaniteRayTracingModeIniCheck covers them.
			if (GIsRHIInitialized)
			{
				WarnIfNaniteRayTracingModeUnsupported(InVariable->GetInt());
			}

			FGlobalComponentRecreateRenderStateContext Context;
		}),
	ECVF_RenderThreadSafe
);

// PostEngineInit rather than EndOfEngineInit: commandlets run it too.
static FDelayedAutoRegisterHelper GNaniteRayTracingModeIniCheck(EDelayedRegisterRunPhase::PostEngineInit, []()
{
	WarnIfNaniteRayTracingModeUnsupported(CVarNaniteRayTracingMode->GetInt());
});

static bool GNaniteRayTracingSkinnedMeshes = true;
static FAutoConsoleVariableRef CVarNaniteRayTracingSkinnedMeshes(
	TEXT("r.RayTracing.Nanite.SkinnedMeshes"),
	GNaniteRayTracingSkinnedMeshes,
	TEXT("Whether Nanite skinned meshes use Nanite ray tracing when r.RayTracing.Nanite.Mode is not 0. When false, the fallback mesh is used instead."),
	FConsoleVariableDelegate::CreateLambda([](IConsoleVariable* InVariable)
		{
			FGlobalComponentRecreateRenderStateContext Context;
		}),
	ECVF_RenderThreadSafe
);

int32 GNaniteCustomDepthEnabled = 1;
static FAutoConsoleVariableRef CVarNaniteCustomDepthStencil(
	TEXT("r.Nanite.CustomDepth"),
	GNaniteCustomDepthEnabled,
	TEXT("Whether to allow Nanite to render in the CustomDepth pass"),
	ECVF_RenderThreadSafe
);

int32 GNaniteProxyRenderMode = 0;
FAutoConsoleVariableRef CVarNaniteProxyRenderMode(
	TEXT("r.Nanite.ProxyRenderMode"),
	GNaniteProxyRenderMode,
	TEXT("Render proxy meshes if Nanite is unsupported.\n")
	TEXT(" 0: Fall back to rendering Nanite proxy meshes if Nanite is unsupported. (default)\n")
	TEXT(" 1: Disable rendering if Nanite is enabled on a mesh but is unsupported, except for static mesh editor toggle.")
	TEXT(" 2: Disable rendering if Nanite is enabled on a mesh but is unsupported.\n"),
	FConsoleVariableDelegate::CreateLambda([](IConsoleVariable* InVariable)
		{
			FGlobalComponentRecreateRenderStateContext Context;
		}),
	ECVF_Scalability | ECVF_RenderThreadSafe
);

static TAutoConsoleVariable<int32> CVarNaniteMaterialQualityDisableMask(
	TEXT("r.Nanite.MinMaterialQuality"),
	0,
	TEXT("Setting material quality below this value disables nanite support.\n")
	TEXT("Note that EMaterialQualityLevel isn't ordered by quality (High=1, Medium=2).\n")
	TEXT("But but for interpreting this cvar we will rearrage so that Medium=1 and High=2."),
	ECVF_ReadOnly | ECVF_RenderThreadSafe
);

#if !(UE_BUILD_SHIPPING || UE_BUILD_TEST)

extern TAutoConsoleVariable<int32> CVarDebugDrawSimpleBones;
extern TAutoConsoleVariable<int32> CVarDebugDrawBoneAxes;

#endif

extern bool AllowLumenCardGenerationForSkeletalMeshes(EShaderPlatform Platform);

namespace Nanite
{
ERayTracingMode GetRayTracingMode()
{
	return ResolveNaniteRayTracingMode(GNaniteRayTracingMode);
}

bool UsesNaniteRayTracingForSkinnedMeshes()
{
	return GetRayTracingMode() != ERayTracingMode::Fallback && GNaniteRayTracingSkinnedMeshes;
}

bool GetSupportsCustomDepthRendering()
{
	return GNaniteCustomDepthEnabled != 0;
}

#if WITH_EDITOR

bool ShouldCookStreamablePagesAsOptional(const ITargetPlatform* TargetPlatform)
{
	if (TargetPlatform)
	{
		return GetDefault<URendererSettings>()->bNaniteStreamableBulkDataOptional.GetValueForPlatform(*TargetPlatform->IniPlatformName());
	}

	return false;
}

#endif

static_assert(sizeof(FPackedCluster) == NANITE_NUM_PACKED_CLUSTER_FLOAT4S * 16, "NANITE_NUM_PACKED_CLUSTER_FLOAT4S out of sync with sizeof(FPackedCluster)");

FResourcePrimitiveInfo::FResourcePrimitiveInfo(const FResources& Resources) :
	ResourceID(Resources.RuntimeResourceID),
	HierarchyOffset(Resources.HierarchyOffset),
	AssemblyTransformOffset(Resources.AssemblyTransformOffset),
	AssemblyTransformCount(Resources.NumAssemblyTransforms)
{
}

void SerializeResources(FArchive& Ar, FResources& Resources, UObject* Owner, bool bCooked)
{
	LLM_SCOPE_BYTAG(Nanite);

#if WITH_EDITOR
	const bool bCookStreamablePagesAsOptional = bCooked && Ar.IsSaving() && ShouldCookStreamablePagesAsOptional(Ar.CookingTarget());
#else
	const bool bCookStreamablePagesAsOptional = false;
#endif
	Resources.Serialize(Ar, Owner, bCooked, bCookStreamablePagesAsOptional);
}

#if WITH_EDITOR
void DropBulkData(FResources& Resources)
{
	if (!Resources.HasStreamingData())
	{
		return;
	}

	if (Resources.ResourceFlags & NANITE_RESOURCE_FLAG_STREAMING_DATA_IN_DDC)
	{
		Resources.StreamablePages.RemoveBulkData();
	}
}
#endif

void FSceneProxyBase::FMaterialSection::ResetToDefaultMaterial(bool bShading, bool bRaster)
{
	UMaterialInterface* ShadingMaterial = bHidden ? GEngine->NaniteHiddenSectionMaterial.Get() : UMaterial::GetDefaultMaterial(MD_Surface);
	FMaterialRenderProxy* DefaultRP = ShadingMaterial->GetRenderProxy();
	if (bShading)
	{
		ShadingMaterialProxy = DefaultRP;
	}
	if (bRaster)
	{
		RasterMaterialProxy = DefaultRP;
	}
}

#if WITH_EDITOR
HHitProxy* FSceneProxyBase::CreateHitProxies(UPrimitiveComponent* Component, TArray<TRefCountPtr<HHitProxy>>& OutHitProxies)
{
	return FSceneProxyBase::CreateHitProxies(Component->GetPrimitiveComponentInterface(), OutHitProxies);
}

HHitProxy* FSceneProxyBase::CreateHitProxies(IPrimitiveComponent* ComponentInterface,TArray<TRefCountPtr<HHitProxy> >& OutHitProxies)
{	
	// Subclasses will have populated OutHitProxies already - update the hit proxy ID before used by GPUScene
	HitProxyIds.SetNumUninitialized(OutHitProxies.Num());
	for (int32 HitProxyId = 0; HitProxyId < HitProxyIds.Num(); ++HitProxyId)
	{
		HitProxyIds[HitProxyId] = OutHitProxies[HitProxyId]->Id;
	}

	// Create a default hit proxy, but don't add it to our internal list (needed for proper collision mesh selection)
	return FPrimitiveSceneProxy::CreateHitProxies(ComponentInterface, OutHitProxies);
}
#endif

float FSceneProxyBase::GetMaterialDisplacementFadeOutSize() const
{
	static const auto CVarNaniteMaxPixelsPerEdge = IConsoleManager::Get().FindTConsoleVariableDataFloat(TEXT("r.Nanite.MaxPixelsPerEdge"));
	const float PixelsPerEdge = CVarNaniteMaxPixelsPerEdge ? CVarNaniteMaxPixelsPerEdge->GetValueOnAnyThread() : 1.0f;
	return MaterialDisplacementFadeOutSize / PixelsPerEdge;
}

void FSceneProxyBase::DrawStaticElementsInternal(FStaticPrimitiveDrawInterface* PDI, const FLightCacheInterface* LCI)
{
}

void FSceneProxyBase::OnMaterialsUpdated(bool bOverrideMaterialRelevance)
{
	CombinedMaterialRelevance = FMaterialRelevance();
	MaxWPOExtent = 0.0f;
	MinMaxMaterialDisplacement = FVector2f::Zero();
	MaterialDisplacementFadeOutSize = UE_MAX_FLT;
	bHasVertexProgrammableRaster = false;
	bHasPixelProgrammableRaster = false;
	bHasDynamicDisplacement = false;
	bHasVoxels = false;
	bHasCurves = false;
	bAnyMaterialAlwaysEvaluatesWorldPositionOffset = false;
	bAnyMaterialHasPixelAnimation = false;

	const bool bUseTessellation = UseNaniteTessellation();

	EShaderPlatform ShaderPlatform = GetScene().GetShaderPlatform();
	bool bVelocityEncodeHasPixelAnimation = VelocityEncodeHasPixelAnimation(ShaderPlatform);

	for (auto& MaterialSection : MaterialSections)
	{
		const UMaterialInterface* ShadingMaterial = MaterialSection.ShadingMaterialProxy->GetMaterialInterface();

		// Update section relevance and combined material relevance
		if (!bOverrideMaterialRelevance)
		{
			MaterialSection.MaterialRelevance = ShadingMaterial->GetRelevance_Concurrent(GetScene().GetShaderPlatform());
			// Only route through the Nanite translucency pipeline when the blend mode is supported (gated by
			// r.Nanite.AllowTranslucency). Otherwise it is handled as an unsupported blend mode and falls back.
			MaterialSection.bTranslucent = Nanite::IsSupportedBlendMode(ShadingMaterial->GetBlendMode()) && IsTranslucentBlendMode(ShadingMaterial->GetBlendMode());
		}
		CombinedMaterialRelevance |= MaterialSection.MaterialRelevance;

		// Now that the material relevance is updated, determine if any material has programmable raster
		const bool bVertexProgrammableRaster = MaterialSection.IsVertexProgrammableRaster(bEvaluateWorldPositionOffset);
		const bool bPixelProgrammableRaster = MaterialSection.IsPixelProgrammableRaster();
		bHasVertexProgrammableRaster |= bVertexProgrammableRaster;
		bHasPixelProgrammableRaster |= bPixelProgrammableRaster;
		
		// Update the RasterMaterialProxy, which is dependent on hidden status and programmable rasterization
		if (MaterialSection.bHidden)
		{
			MaterialSection.RasterMaterialProxy = GEngine->NaniteHiddenSectionMaterial.Get()->GetRenderProxy();
		}
		else if (bVertexProgrammableRaster || bPixelProgrammableRaster || MaterialSection.bTranslucent)
		{
			MaterialSection.RasterMaterialProxy = MaterialSection.ShadingMaterialProxy;
		}
		else
		{
			MaterialSection.RasterMaterialProxy = UMaterial::GetDefaultMaterial(MD_Surface)->GetRenderProxy();
		}

		// Determine if we need to always evaluate WPO for this material slot.
		const bool bHasWPO = MaterialSection.MaterialRelevance.bUsesWorldPositionOffset;
		MaterialSection.bAlwaysEvaluateWPO = bHasWPO && ShadingMaterial->ShouldAlwaysEvaluateWorldPositionOffset();
		bAnyMaterialAlwaysEvaluatesWorldPositionOffset |= MaterialSection.bAlwaysEvaluateWPO;

		// Determine if has any pixel animation.
		bAnyMaterialHasPixelAnimation |= ShadingMaterial->HasPixelAnimation() && bVelocityEncodeHasPixelAnimation && IsOpaqueOrMaskedBlendMode(ShadingMaterial->GetBlendMode());

		bHasVoxels |= MaterialSection.bHasVoxels;
		bHasCurves |= MaterialSection.bHasCurves;

		// Determine max extent of WPO. Don't gate this on bEvaluateWorldPositionOffset: it can be toggled at runtime without updating
		// materials, and GetMaxWorldPositionOffsetExtent() already returns 0 when WPO isn't evaluated.
		if (bHasWPO)
		{
			MaterialSection.MaxWPOExtent = ShadingMaterial->GetMaxWorldPositionOffsetDisplacement();
			MaxWPOExtent = FMath::Max(MaxWPOExtent, MaterialSection.MaxWPOExtent);
		}
		else
		{
			MaterialSection.MaxWPOExtent = 0.0f;
		}

		// Determine min/max tessellation displacement
		if (bUseTessellation && MaterialSection.MaterialRelevance.bUsesDisplacement)
		{
			MaterialSection.DisplacementScaling = ShadingMaterial->GetDisplacementScaling();
			if (ShadingMaterial->IsDisplacementFadeEnabled())
			{
				MaterialSection.DisplacementFadeRange = ShadingMaterial->GetDisplacementFadeRange();

				// Determine the smallest pixel size of the maximum amount of displacement before it has entirely faded out
				// NOTE: If the material is ALSO masked, we can't disable it based on tessellation fade (must be manually set
				// to be disabled by PixelProgrammableDistance otherwise non-obvious side effects could occur)
				MaterialDisplacementFadeOutSize = FMath::Min3(
					MaterialSection.MaterialRelevance.bMasked ? 0.0f : MaterialDisplacementFadeOutSize,
					MaterialSection.DisplacementFadeRange.StartSizePixels,
					MaterialSection.DisplacementFadeRange.EndSizePixels
				);
			}
			else
			{
				MaterialSection.DisplacementFadeRange = FDisplacementFadeRange::Invalid();
				MaterialDisplacementFadeOutSize = 0.0f; // never disable pixel programmable rasterization
			}
			
			const float MinDisplacement = (0.0f - MaterialSection.DisplacementScaling.Center) * MaterialSection.DisplacementScaling.Magnitude;
			const float MaxDisplacement = (1.0f - MaterialSection.DisplacementScaling.Center) * MaterialSection.DisplacementScaling.Magnitude;

			MinMaxMaterialDisplacement.X = FMath::Min(MinMaxMaterialDisplacement.X, MinDisplacement);
			MinMaxMaterialDisplacement.Y = FMath::Max(MinMaxMaterialDisplacement.Y, MaxDisplacement);

			bHasDynamicDisplacement = true;
		}
		else
		{
			MaterialSection.DisplacementScaling = FDisplacementScaling();
			MaterialSection.DisplacementFadeRange = FDisplacementFadeRange::Invalid();

			// If we have a material that is pixel programmable but not using tessellation, we can never disable pixel programmable
			// rasterization due to displacement fade (though note we still might disable it due to PixelProgrammableDistance)
			if (bPixelProgrammableRaster)
			{
				MaterialDisplacementFadeOutSize = 0.0f;
			}
		}
	}

	if (!bHasDynamicDisplacement)
	{
		MaterialDisplacementFadeOutSize = 0.0f;
	}
}

bool FSceneProxyBase::SupportsAlwaysVisible() const
{
	// Editor viewports need per-primitive relevance for selection and hit proxies.
	if (GIsEditor)
	{
		return false;
	}

	if (Nanite::GetSupportsCustomDepthRendering() && ShouldRenderCustomDepth())
	{
		// Custom depth/stencil is not supported yet.
		return false;
	}

	if (GetLightingChannelMask() != GetDefaultLightingChannelMask())
	{
		// Lighting channels are not supported yet.
		return false;
	}

	static bool bAllowStaticLighting = FReadOnlyCVARCache::AllowStaticLighting();
	if (bAllowStaticLighting)
	{
		// Static lighting is not supported
		return false;
	}

	// Always visible
	return true;
}

#if RHI_RAYTRACING
void FSceneProxyBase::SetupRayTracingMaterials(TArray<FMeshBatch>& OutMaterials) const
{
	OutMaterials.SetNum(MaterialSections.Num());

	for (int32 SectionIndex = 0; SectionIndex < OutMaterials.Num(); ++SectionIndex)
	{
		const FMaterialSection& MaterialSection = MaterialSections[SectionIndex];

		const bool bWireframe = false;
		const bool bUseReversedIndices = false;

		FMeshBatch& MeshBatch = OutMaterials[SectionIndex];
		FMeshBatchElement& MeshBatchElement = MeshBatch.Elements[0];

		MeshBatch.VertexFactory = GVertexFactoryResource.GetVertexFactory();
		MeshBatch.MaterialRenderProxy = MaterialSection.ShadingMaterialProxy;
		MeshBatch.bWireframe = bWireframe;
		MeshBatch.SegmentIndex = SectionIndex;
		MeshBatch.LODIndex = 0;
		MeshBatch.CastRayTracedShadow = MaterialSection.bCastShadow && CastsDynamicShadow(); // Relying on BuildInstanceMaskAndFlags(...) to check Material.CastsRayTracedShadows()

		MeshBatchElement.PrimitiveUniformBufferResource = &GIdentityPrimitiveUniformBuffer;
	}
}
#endif // RHI_RAYTRACING

FSceneProxy::FSceneProxy(const FMaterialAudit& MaterialAudit, const FStaticMeshSceneProxyDesc& ProxyDesc, const TSharedPtr<FInstanceDataSceneProxy, ESPMode::ThreadSafe>& InInstanceDataSceneProxy)
: FSceneProxyBase(ProxyDesc)
, MeshInfo(ProxyDesc)
, RenderData(ProxyDesc.GetStaticMesh()->GetRenderData())
, StaticMesh(ProxyDesc.GetStaticMesh())
, StaticMeshBounds(ProxyDesc.GetStaticMesh()->GetBounds())
#if NANITE_ENABLE_DEBUG_RENDERING
, Owner(ProxyDesc.GetOwner())
, LightMapResolution(ProxyDesc.GetStaticLightMapResolution())
, BodySetup(ProxyDesc.GetBodySetup())
, CollisionTraceFlag(ECollisionTraceFlag::CTF_UseSimpleAndComplex)
, CollisionResponse(ProxyDesc.GetCollisionResponseToChannels())
, ForcedLodModel(ProxyDesc.ForcedLodModel)
, LODForCollision(ProxyDesc.GetStaticMesh()->LODForCollision)
, bDrawMeshCollisionIfComplex(ProxyDesc.bDrawMeshCollisionIfComplex)
, bDrawMeshCollisionIfSimple(ProxyDesc.bDrawMeshCollisionIfSimple)
#endif
{
	LLM_SCOPE_BYTAG(Nanite);

	const bool bIsInstancedMesh = InInstanceDataSceneProxy.IsValid();
	if (bIsInstancedMesh)
	{
		// Nanite supports the GPUScene instance data buffer.
		InstanceDataSceneProxy = InInstanceDataSceneProxy;
		SetupInstanceSceneDataBuffers(InstanceDataSceneProxy->GeInstanceSceneDataBuffers());
	}

	Resources = ProxyDesc.GetNaniteResources();

	// This should always be valid.
	checkSlow(Resources && Resources->PageStreamingStates.Num() > 0);

	DistanceFieldSelfShadowBias = FMath::Max(ProxyDesc.bOverrideDistanceFieldSelfShadowBias ? ProxyDesc.DistanceFieldSelfShadowBias : ProxyDesc.GetStaticMesh()->DistanceFieldSelfShadowBias, 0.0f);

	// Use fast path that does not update static draw lists.
	bStaticElementsAlwaysUseProxyPrimitiveUniformBuffer = true;

	// Nanite always uses GPUScene, so we can skip expensive primitive uniform buffer updates.
	bVFRequiresPrimitiveUniformBuffer = false;

	// Indicates if 1 or more materials contain settings not supported by Nanite.
	bHasMaterialErrors = false;

	InstanceWPODisableDistance = ProxyDesc.WorldPositionOffsetDisableDistance;
	PixelProgrammableDistance = ProxyDesc.NanitePixelProgrammableDistance;

	SetWireframeColor(ProxyDesc.GetWireframeColor());

	const bool bHasSurfaceStaticLighting = MeshInfo.GetLightMap() != nullptr || MeshInfo.GetShadowMap() != nullptr;

	const uint32 FirstLODIndex = 0; // Only data from LOD0 is used.
	const FStaticMeshLODResources& MeshResources = RenderData->LODResources[FirstLODIndex];
	const FStaticMeshSectionArray& MeshSections = MeshResources.Sections;

	// Copy the pointer to the volume data, async building of the data may modify the one on FStaticMeshLODResources while we are rendering
	DistanceFieldData = MeshResources.DistanceFieldData;
	CardRepresentationData = MeshResources.CardRepresentationData;
	bHasRuntimeCardRepresentationData = false;

	bEvaluateWorldPositionOffset = ProxyDesc.bEvaluateWorldPositionOffset;
	
	bCompatibleWithLumenCardSharing = MaterialAudit.bCompatibleWithLumenCardSharing;

	const int32 NumMeshSections = MeshSections.Num();
	if (NumMeshSections == 0)
	{	
		UE_LOGF(LogStaticMesh, Error,
			"Nanite static mesh has no mesh sections in LOD0. Rendering will fail for this scene proxy (%ls).",
			*StaticMesh->GetPathName());
	}

	MaterialSections.SetNum(NumMeshSections);

	for (int32 SectionIndex = 0; SectionIndex < NumMeshSections; ++SectionIndex)
	{
		const FStaticMeshSection& MeshSection = MeshSections[SectionIndex];
		FMaterialSection& MaterialSection = MaterialSections[SectionIndex];
		MaterialSection.MaterialIndex = MeshSection.MaterialIndex;
		MaterialSection.bHidden = false;
		MaterialSection.bCastShadow = MeshSection.bCastShadow;
	#if WITH_EDITORONLY_DATA
		MaterialSection.bSelected = false;
		if (GIsEditor)
		{
			if (ProxyDesc.SelectedEditorMaterial != INDEX_NONE)
			{
				MaterialSection.bSelected = (ProxyDesc.SelectedEditorMaterial == MaterialSection.MaterialIndex);
			}
			else if (ProxyDesc.SelectedEditorSection != INDEX_NONE)
			{
				MaterialSection.bSelected = (ProxyDesc.SelectedEditorSection == SectionIndex);
			}

			// If material is hidden, then skip the raster
			if ((ProxyDesc.MaterialIndexPreview != INDEX_NONE) && (ProxyDesc.MaterialIndexPreview != MaterialSection.MaterialIndex))
			{
				MaterialSection.bHidden = true;
			}

			// If section is hidden, then skip the raster
			if ((ProxyDesc.SectionIndexPreview != INDEX_NONE) && (ProxyDesc.SectionIndexPreview != SectionIndex))
			{
				MaterialSection.bHidden = true;
			}
		}
	#endif

		// Keep track of highest observed material index.
		MaterialMaxIndex = FMath::Max(MaterialSection.MaterialIndex, MaterialMaxIndex);

		MaterialSection.bHasVoxels = NaniteVoxelsSupported() && (Resources->VoxelMaterialsMask & (1ull << MaterialSection.MaterialIndex)) != 0;
		MaterialSection.bHasCurves = NaniteCurvesSupported() && Resources->NumInputCurves > 0;
		bool bHasAssemblies = NaniteAssembliesSupported() && Resources->NumAssemblyTransforms > 0;

		UMaterialInterface* ShadingMaterial = nullptr;			// Source asset, for usage checks
		IMaterial* ShadingRuntimeMaterial = nullptr;			// Runtime rendered asset (may differ from ShadingMaterial for MIDs)
		if (!MaterialSection.bHidden)
		{
			// Get the shading material
			ShadingMaterial = MaterialAudit.GetMaterial(MaterialSection.MaterialIndex);

			MaterialSection.LocalUVDensities = MaterialAudit.GetLocalUVDensities(MaterialSection.MaterialIndex);

			// Copy over per-instance material flags for this section
			MaterialSection.bHasPerInstanceRandomID = MaterialAudit.HasPerInstanceRandomID(MaterialSection.MaterialIndex);
			MaterialSection.bHasPerInstanceCustomData = MaterialAudit.HasPerInstanceCustomData(MaterialSection.MaterialIndex);

			// Set the IsUsedWithInstancedStaticMeshes usage so per instance random and custom data get compiled
			// in by the HLSL translator in cases where only Nanite scene proxies have rendered with this material
			// which would result in this usage not being set by FInstancedStaticMeshSceneProxy::SetupProxy()
			if (bIsInstancedMesh && ShadingMaterial && !ShadingMaterial->CheckMaterialUsage_Concurrent(MATUSAGE_InstancedStaticMeshes))
			{
				ShadingMaterial = nullptr;
			}

			if (bHasSurfaceStaticLighting && ShadingMaterial && !ShadingMaterial->CheckMaterialUsage_Concurrent(MATUSAGE_StaticLighting))
			{
				ShadingMaterial = nullptr;
			}

			if (MaterialSection.bHasVoxels && ShadingMaterial && !ShadingMaterial->CheckMaterialUsage_Concurrent(MATUSAGE_Voxels))
			{
				ShadingMaterial = nullptr;
			}

			if (MaterialSection.bHasCurves && ShadingMaterial && !ShadingMaterial->CheckMaterialUsage_Concurrent(MATUSAGE_Curves))
			{
				ShadingMaterial = nullptr;
			}

			if (bHasAssemblies && ShadingMaterial && !ShadingMaterial->CheckMaterialUsage_Concurrent(MATUSAGE_NaniteAssemblies))
			{
				ShadingMaterial = nullptr;
			}

			// If the usage checks passed, and audit returns a valid result (points to ShadingMaterial, as opposed to a fallback),
			// set ShadingRuntimeMaterial.
			if (ShadingMaterial)
			{
				IMaterial* RuntimeMaterial = ProxyDesc.GetMaterial(MaterialSection.MaterialIndex, /*bDoingNaniteMaterialAudit*/ true);
				if (RuntimeMaterial && RuntimeMaterial->GetSourceAsset() == ShadingMaterial)
				{
					ShadingRuntimeMaterial = RuntimeMaterial;
				}
			}
		}

		if (ShadingMaterial == nullptr || ProxyDesc.UsePSOPrecacheFallbackMaterial())
		{
			UMaterialInterface* FallbackMaterial = (ProxyDesc.UsePSOPrecacheFallbackMaterial() && UPSOPrecacheSettingsManager::GetFallbackMaterial()) ? UPSOPrecacheSettingsManager::GetFallbackMaterial() : UMaterial::GetDefaultMaterial(MD_Surface);
			ShadingMaterial = MaterialSection.bHidden ? GEngine->NaniteHiddenSectionMaterial.Get() : FallbackMaterial;
			ShadingRuntimeMaterial = nullptr;
		}

		FMaterialRenderProxy* ShadingMaterialProxy = ShadingRuntimeMaterial ? ShadingRuntimeMaterial->GetRenderProxy() : nullptr;
		MaterialSection.ShadingMaterialProxy = ShadingMaterialProxy ? ShadingMaterialProxy : ShadingMaterial->GetRenderProxy();
		MaterialSection.bTranslucent = MaterialAudit.HasTranslucency(MaterialSection.MaterialIndex);
	}

	// Now that the material sections are initialized, we can make material-dependent calculations
	OnMaterialsUpdated();

	// Nanite supports distance field representation for fully opaque meshes.
	bSupportsDistanceFieldRepresentation = CombinedMaterialRelevance.bOpaque && DistanceFieldData && DistanceFieldData->IsValid();;

	// Find the first LOD with any vertices (ie that haven't been stripped)
	int32 FirstAvailableLOD = 0;
	for (; FirstAvailableLOD < RenderData->LODResources.Num(); FirstAvailableLOD++)
	{
		if (RenderData->LODResources[FirstAvailableLOD].GetNumVertices() > 0)
		{
			break;
		}
	}

	const int32 SMCurrentMinLOD = ProxyDesc.GetStaticMesh()->GetMinLODIdx();
	int32 EffectiveMinLOD = ProxyDesc.bOverrideMinLOD ? ProxyDesc.MinLOD : SMCurrentMinLOD;
	ClampedMinLOD = FMath::Clamp(EffectiveMinLOD, FirstAvailableLOD, RenderData->LODResources.Num() - 1);

#if RHI_RAYTRACING
	const int32 RayTracingClampedMinLOD = RenderData->RayTracingProxy != nullptr && RenderData->RayTracingProxy->bUsingRenderingLODs ? ClampedMinLOD : 0;

	bSupportRayTracing = IsRayTracingEnabled() && ProxyDesc.GetStaticMesh()->bSupportRayTracing;

	if (bSupportRayTracing && !ensureMsgf(RenderData->RayTracingProxy, TEXT("StaticMesh [%s] missing RayTracingProxy."), StaticMesh ? *StaticMesh->GetName() : TEXT("None")))
	{
		bSupportRayTracing = false;
	}

	if (bSupportRayTracing)
	{
		const FRayTracingWPOConfig WPOConfig = ResolveRayTracingWPOConfig(GetRayTracingWPOInputs(ProxyDesc.bEvaluateWorldPositionOffsetInRayTracing));

		bHasRayTracingRepresentation = WPOConfig.bHasRayTracingRepresentation;
		bDynamicRayTracingGeometry = WPOConfig.bDynamicRayTracingGeometry;
	}

	if (bHasRayTracingRepresentation)
	{
		// Pre-allocate RayTracingFallbackLODs. Dynamic resize is unsafe as the FFallbackLODInfo constructor queues up a rendering command with a reference to itself.
		RayTracingFallbackLODs.Reserve(RenderData->RayTracingProxy->LODs.Num());

		for (int32 LODIndex = 0; LODIndex < RenderData->RayTracingProxy->LODs.Num(); LODIndex++)
		{
			const FStaticMeshRayTracingProxyLOD& RayTracingLOD = RenderData->RayTracingProxy->LODs[LODIndex];

			new (RayTracingFallbackLODs) FFallbackLODInfo(ProxyDesc, *RayTracingLOD.VertexBuffers, *RayTracingLOD.Sections, UE::StaticMesh::GetRayTracingLODVertexFactories(*RenderData)[LODIndex], LODIndex, RayTracingClampedMinLOD);
		}
	}
#endif

#if NANITE_ENABLE_DEBUG_RENDERING
	{
		// Pre-allocate FallbackLODs. Dynamic resize is unsafe as the FFallbackLODInfo constructor queues up a rendering command with a reference to itself.
		FallbackLODs.Reserve(RenderData->LODResources.Num());

		for (int32 LODIndex = 0; LODIndex < RenderData->LODResources.Num(); LODIndex++)
		{
			const FStaticMeshLODResources& LOD = RenderData->LODResources[LODIndex];

			new (FallbackLODs) FFallbackLODInfo(ProxyDesc, LOD.VertexBuffers, LOD.Sections, UE::StaticMesh::GetLODVertexFactories(*RenderData)[LODIndex], LODIndex, ClampedMinLOD);
		}
	}
#endif

#if NANITE_ENABLE_DEBUG_RENDERING
	if (BodySetup)
	{
		CollisionTraceFlag = BodySetup->GetCollisionTraceFlag();
	}
#endif

	FilterFlags = bIsInstancedMesh ? EFilterFlags::InstancedStaticMesh : EFilterFlags::StaticMesh;
	FilterFlags |= ProxyDesc.Mobility == EComponentMobility::Static ? EFilterFlags::StaticMobility : EFilterFlags::NonStaticMobility;

	bReverseCulling = ProxyDesc.bReverseCulling;
	bSupportsMaterialCache = CombinedMaterialRelevance.bSamplesMaterialCache;

	if (bSupportsMaterialCache)
	{
		bAutoBindsMaterialCacheField = DoesAnyMaterialAutoBindMaterialCacheField(ProxyDesc);
	}

	bOpaqueOrMasked = true; // Nanite only supports opaque
	UpdateVisibleInLumenScene();

	MeshPaintTextureResource = ProxyDesc.GetMeshPaintTextureResource();
	MeshPaintTextureCoordinateIndex = ProxyDesc.MeshPaintTextureCoordinateIndex;

	if (ProxyDesc.ShouldCreateMaterialCacheProxy())
	{
		for (UMaterialCacheVirtualTexture* MaterialCacheTexture : ProxyDesc.MaterialCacheTextures)
		{
			if (FMaterialCacheVirtualTextureRenderProxy* RenderProxy = MaterialCacheTexture->CreateRenderProxy(
				ProxyDesc.MaterialCacheUVRegion,
				ProxyDesc.MaterialCacheTextureCoordinateIndex
			))
			{
				MaterialCacheRenderProxies.Emplace(RenderProxy);
			}
		}
		
		MaterialCacheDescriptor = PackMaterialCacheDescriptor(
			UINT16_MAX,
			ProxyDesc.MaterialCacheTextureCoordinateIndex
		);
	}
}

FSceneProxy::FSceneProxy(const FMaterialAudit& MaterialAudit, const FInstancedStaticMeshSceneProxyDesc& InProxyDesc)
	: FSceneProxy(MaterialAudit, InProxyDesc, InProxyDesc.InstanceDataSceneProxy)
{
	LLM_SCOPE_BYTAG(Nanite);

	// Nanite meshes do not deform internally
	bHasDeformableMesh = false;

#if WITH_EDITOR
	const bool bSupportInstancePicking = HasPerInstanceHitProxies() && SMInstanceElementDataUtil::SMInstanceElementsEnabled();
	HitProxyMode = bSupportInstancePicking ? EHitProxyMode::PerInstance : EHitProxyMode::MaterialSection;

	if (HitProxyMode == EHitProxyMode::PerInstance)
	{
		bHasSelectedInstances = InProxyDesc.bHasSelectedInstances;

		if (bHasSelectedInstances)
		{
			// If we have selected indices, mark scene proxy as selected.
			SetSelection_GameThread(true);
		}
	}
#endif

	MinDrawDistance = InProxyDesc.InstanceMinDrawDistance;
	EndCullDistance = InProxyDesc.InstanceEndCullDistance;
}

FSceneProxy::FSceneProxy(const FMaterialAudit& MaterialAudit, UStaticMeshComponent* Component, const TSharedPtr<FInstanceDataSceneProxy, ESPMode::ThreadSafe>& InInstanceDataSceneProxy)
	: FSceneProxy(MaterialAudit, FStaticMeshSceneProxyDesc(Component), InInstanceDataSceneProxy)
{
}

FSceneProxy::FSceneProxy(const FMaterialAudit& MaterialAudit, UInstancedStaticMeshComponent* Component)
	: FSceneProxy(MaterialAudit, FInstancedStaticMeshSceneProxyDesc(Component))
{
}

FSceneProxy::FSceneProxy(const FMaterialAudit& MaterialAudit, UHierarchicalInstancedStaticMeshComponent* Component)
: FSceneProxy(MaterialAudit, static_cast<UInstancedStaticMeshComponent*>(Component))
{
	bIsHierarchicalInstancedStaticMesh = true;

	switch (Component->GetViewRelevanceType())
	{
	case EHISMViewRelevanceType::Grass:
		FilterFlags = EFilterFlags::Grass;
		bIsLandscapeGrass = true;
		break;
	case EHISMViewRelevanceType::Foliage:
		FilterFlags = EFilterFlags::Foliage;
		break;
	default:
		FilterFlags = EFilterFlags::InstancedStaticMesh;
		break;
	}
	FilterFlags |= Component->Mobility == EComponentMobility::Static ? EFilterFlags::StaticMobility : EFilterFlags::NonStaticMobility;
}

FSceneProxy::~FSceneProxy()
{
#if RHI_RAYTRACING
	ReleaseDynamicRayTracingGeometries();
#endif

	if (bHasRuntimeCardRepresentationData)
	{
		delete CardRepresentationData;
		CardRepresentationData = nullptr;
		bHasRuntimeCardRepresentationData = false;
	}
}

void FSceneProxy::CreateRenderThreadResources(FRHICommandListBase& RHICmdList)
{
	check(Resources->RuntimeResourceID != INDEX_NONE && Resources->HierarchyOffset != INDEX_NONE);

#if RHI_RAYTRACING
	if (IsRayTracingEnabled() && bDynamicRayTracingGeometry)
	{
		CreateDynamicRayTracingGeometries(RHICmdList);
	}
#endif

	MeshPaintTextureDescriptor = MeshPaintVirtualTexture::GetTextureDescriptor(MeshPaintTextureResource, MeshPaintTextureCoordinateIndex);
}

void FSceneProxy::OnEvaluateWorldPositionOffsetChanged_RenderThread()
{
	bHasVertexProgrammableRaster = false;
	for (FMaterialSection& MaterialSection : MaterialSections)
	{
		const bool bVertexProgrammable = MaterialSection.IsVertexProgrammableRaster(bEvaluateWorldPositionOffset);
		const bool bPixelProgrammable = MaterialSection.IsPixelProgrammableRaster();
		if (bVertexProgrammable || bPixelProgrammable)
		{
			MaterialSection.RasterMaterialProxy = MaterialSection.ShadingMaterialProxy;
			bHasVertexProgrammableRaster |= bVertexProgrammable;
		}
		else
		{
			MaterialSection.ResetToDefaultMaterial(false, true);
		}
	}

	GetRendererModule().RequestStaticMeshUpdate(GetPrimitiveSceneInfo());
}

SIZE_T FSceneProxy::GetTypeHash() const
{
	static size_t UniquePointer;
	return reinterpret_cast<size_t>(&UniquePointer);
}

FPrimitiveViewRelevance FSceneProxy::GetViewRelevance(const FSceneView* View) const
{
	LLM_SCOPE_BYTAG(Nanite);

#if NANITE_ENABLE_DEBUG_RENDERING
	const bool bOptimizedRelevance = false;
#else
	const bool bOptimizedRelevance = true;
#endif

	FPrimitiveViewRelevance Result;
	Result.bDrawRelevance = IsShown(View) && !!View->Family->EngineShowFlags.As<FPrimitiveShowFlags>().NaniteMeshes;
	Result.bShadowRelevance = IsShadowCast(View);
	Result.bRenderCustomDepth = Nanite::GetSupportsCustomDepthRendering() && ShouldRenderCustomDepth();
	Result.bUsesLightingChannels = GetLightingChannelMask() != GetDefaultLightingChannelMask();

	// Always render the Nanite mesh data with static relevance.
	Result.bStaticRelevance = true;

	// Should always be covered by constructor of Nanite scene proxy.
	Result.bRenderInMainPass = true;

	if (bOptimizedRelevance) // No dynamic relevance if optimized.
	{
		CombinedMaterialRelevance.SetPrimitiveViewRelevance(Result);
		Result.bVelocityRelevance = DrawsVelocity();
	}
	else
	{
	#if WITH_EDITOR
		//only check these in the editor
		Result.bEditorVisualizeLevelInstanceRelevance = IsEditingLevelInstanceChild();
		Result.bEditorStaticSelectionRelevance = (WantsEditorEffects() || IsSelected() || IsHovered());
	#endif

	#if NANITE_ENABLE_DEBUG_RENDERING
		bool bDrawSimpleCollision = false, bDrawComplexCollision = false;
		const bool bInCollisionView = IsCollisionView(View->Family->EngineShowFlags, bDrawSimpleCollision, bDrawComplexCollision);
	#else
		bool bInCollisionView = false;
	#endif

		// Set dynamic relevance for overlays like collision and bounds.
		bool bSetDynamicRelevance = false;
	#if !(UE_BUILD_SHIPPING) || WITH_EDITOR
		bSetDynamicRelevance |= (
			// Nanite doesn't respect rich view enabling dynamic relevancy.
			//IsRichView(*View->Family) ||
			View->Family->EngineShowFlags.As<FDebugShowFlags>().Collision ||
			bInCollisionView ||
			View->Family->EngineShowFlags.As<FDebugShowFlags>().Bounds ||
			View->Family->EngineShowFlags.As<FVisualizeShowFlags>().VisualizeInstanceUpdates
		);
	#endif
	#if NANITE_ENABLE_DEBUG_RENDERING
		bSetDynamicRelevance |= bDrawMeshCollisionIfComplex || bDrawMeshCollisionIfSimple;
	#endif

		if (bSetDynamicRelevance)
		{
			Result.bDynamicRelevance = true;

		#if NANITE_ENABLE_DEBUG_RENDERING
			// If we want to draw collision, needs to make sure we are considered relevant even if hidden
			if (View->Family->EngineShowFlags.As<FDebugShowFlags>().Collision || bInCollisionView)
			{
				Result.bDrawRelevance = true;
			}
		#endif
		}

		if (!View->Family->EngineShowFlags.As<FPrimitiveShowFlags>().Materials
		#if NANITE_ENABLE_DEBUG_RENDERING
			|| bInCollisionView
		#endif
			)
		{
			Result.bOpaque = true;
		}

		CombinedMaterialRelevance.SetPrimitiveViewRelevance(Result);
		Result.bVelocityRelevance = Result.bOpaque && Result.bRenderInMainPass && DrawsVelocity();
	}

	return Result;
}

void FSceneProxy::GetLightRelevance(const FLightSceneProxy* LightSceneProxy, bool& bDynamic, bool& bRelevant, bool& bLightMapped, bool& bShadowMapped) const
{
	// Attach the light to the primitive's static meshes.
	const ELightInteractionType InteractionType = MeshInfo.GetInteraction(LightSceneProxy).GetType();
	bRelevant     = (InteractionType != LIT_CachedIrrelevant);
	bDynamic      = (InteractionType == LIT_Dynamic);
	bLightMapped  = (InteractionType == LIT_CachedLightMap || InteractionType == LIT_CachedIrrelevant);
	bShadowMapped = (InteractionType == LIT_CachedSignedDistanceFieldShadowMap2D);
}

#if WITH_EDITOR

FORCENOINLINE HHitProxy* FSceneProxy::CreateHitProxies(UPrimitiveComponent* Component, TArray<TRefCountPtr<HHitProxy>>& OutHitProxies)
{
	return FSceneProxy::CreateHitProxies(Component->GetPrimitiveComponentInterface(), OutHitProxies);
}

FORCENOINLINE HHitProxy* FSceneProxy::CreateHitProxies(IPrimitiveComponent* Component, TArray<TRefCountPtr<HHitProxy>>& OutHitProxies)
{
	LLM_SCOPE_BYTAG(Nanite);

	switch (HitProxyMode)
	{
		case FSceneProxyBase::EHitProxyMode::MaterialSection:
		{
			// Generate separate hit proxies for each material section, so that we can perform hit tests against each one.
			for (int32 SectionIndex = 0; SectionIndex < MaterialSections.Num(); ++SectionIndex)
			{
				FMaterialSection& Section = MaterialSections[SectionIndex];
				HHitProxy* HitProxy = Component->CreateMeshHitProxy(SectionIndex, SectionIndex);

				if (!HitProxy)
				{
					// There's no owning actor for this component to select, just create an ownerless one
					HitProxy = new HHitProxy(HPP_World);
				}

				check(Section.HitProxyId == FHitProxyId());
				Section.HitProxyId = HitProxy->Id;
				OutHitProxies.Add(HitProxy);
			}
			break;
		}

		case FSceneProxyBase::EHitProxyMode::PerInstance:
		{
			// Note: the instance data proxy handles the hitproxy lifetimes internally as the update cadence does not match FPrimitiveSceneInfo ctor cadence
			break;
		}

		default:
			break;
	}

	return Super::CreateHitProxies(Component, OutHitProxies);
}

#endif

FSceneProxy::FMeshInfo::FMeshInfo(const FStaticMeshSceneProxyDesc& InProxyDesc)
{
	LLM_SCOPE_BYTAG(Nanite);

	// StaticLighting only supported by UStaticMeshComponents & derived classes for the moment
	const UStaticMeshComponent* Component =  InProxyDesc.GetUStaticMeshComponent();
	if (!Component)
	{
		return;
	}

	if (Component->GetLightmapType() == ELightmapType::ForceVolumetric)
	{
		SetGlobalVolumeLightmap(true);
	}
#if WITH_EDITOR
	else if (Component && FStaticLightingSystemInterface::GetPrimitiveMeshMapBuildData(Component, 0))
	{
		const FMeshMapBuildData* MeshMapBuildData = FStaticLightingSystemInterface::GetPrimitiveMeshMapBuildData(Component, 0);
		if (MeshMapBuildData)
		{
			SetLightMap(MeshMapBuildData->LightMap);
			SetShadowMap(MeshMapBuildData->ShadowMap);
			SetResourceCluster(MeshMapBuildData->ResourceCluster);
			bCanUsePrecomputedLightingParametersFromGPUScene = true;
			IrrelevantLights = MeshMapBuildData->IrrelevantLights;
		}
	}
#endif
	else if (InProxyDesc.LODData.Num() > 0)
	{
		const FStaticMeshComponentLODInfo& ComponentLODInfo = InProxyDesc.LODData[0];

		const FMeshMapBuildData* MeshMapBuildData = Component->GetMeshMapBuildData(ComponentLODInfo);
		if (MeshMapBuildData)
		{
			SetLightMap(MeshMapBuildData->LightMap);
			SetShadowMap(MeshMapBuildData->ShadowMap);
			SetResourceCluster(MeshMapBuildData->ResourceCluster);
			bCanUsePrecomputedLightingParametersFromGPUScene = true;
			IrrelevantLights = MeshMapBuildData->IrrelevantLights;
		}
	}
}

FLightInteraction FSceneProxy::FMeshInfo::GetInteraction(const FLightSceneProxy* LightSceneProxy) const
{
	// Ask base class
	ELightInteractionType LightInteraction = GetStaticInteraction(LightSceneProxy, IrrelevantLights);

	if (LightInteraction != LIT_MAX)
	{
		return FLightInteraction(LightInteraction);
	}

	// Use dynamic lighting if the light doesn't have static lighting.
	return FLightInteraction::Dynamic();
}

#if RHI_RAYTRACING || NANITE_ENABLE_DEBUG_RENDERING

// Loosely copied from FStaticMeshSceneProxy::FLODInfo::FLODInfo and modified for Nanite fallback
// TODO: Refactor all this to share common code with Nanite and regular SM scene proxy
FSceneProxy::FFallbackLODInfo::FFallbackLODInfo(
	const FStaticMeshSceneProxyDesc& InProxyDesc,
	const FStaticMeshVertexBuffers& InVertexBuffers,
	const FStaticMeshSectionArray& InSections,
	const FStaticMeshVertexFactories& InVertexFactories,
	int32 LODIndex,
	int32 InClampedMinLOD
)
{
	if (LODIndex < InProxyDesc.LODData.Num() && LODIndex >= InClampedMinLOD)
	{
		const FStaticMeshComponentLODInfo& ComponentLODInfo = InProxyDesc.LODData[LODIndex];

		// Initialize this LOD's overridden vertex colors, if it has any
		if (ComponentLODInfo.OverrideVertexColors)
		{
			bool bBroken = false;
			for (int32 SectionIndex = 0; SectionIndex < InSections.Num(); SectionIndex++)
			{
				const FStaticMeshSection& Section = InSections[SectionIndex];
				if (Section.MaxVertexIndex >= ComponentLODInfo.OverrideVertexColors->GetNumVertices())
				{
					bBroken = true;
					break;
				}
			}
			if (!bBroken)
			{
				// the instance should point to the loaded data to avoid copy and memory waste
				OverrideColorVertexBuffer = ComponentLODInfo.OverrideVertexColors;
				check(OverrideColorVertexBuffer->GetStride() == sizeof(FColor)); //assumed when we set up the stream
				{
					TUniformBufferRef<FLocalVertexFactoryUniformShaderParameters>* UniformBufferPtr = &OverrideColorVFUniformBuffer;
					const FLocalVertexFactory* LocalVF = &InVertexFactories.VertexFactoryOverrideColorVertexBuffer;
					FColorVertexBuffer* VertexBuffer = OverrideColorVertexBuffer;

					//temp measure to identify nullptr crashes deep in the renderer
					FString ComponentPathName = InProxyDesc.GetPathName();
					checkf(InVertexBuffers.PositionVertexBuffer.GetNumVertices() > 0, TEXT("LOD: %i of PathName: %s has an empty position stream."), LODIndex, *ComponentPathName);

					ENQUEUE_RENDER_COMMAND(FLocalVertexFactoryCopyData)(
						[UniformBufferPtr, LocalVF, LODIndex, VertexBuffer, ComponentPathName] (FRHICommandListBase&)
						{
							if (RHISupportsManualVertexFetch(LocalVF->GetShaderPlatform()))
							{
								checkf(LocalVF->GetTangentsSRV(), TEXT("LOD: %i of PathName: %s has a null tangents srv."), LODIndex, *ComponentPathName);
								checkf(LocalVF->GetTextureCoordinatesSRV(), TEXT("LOD: %i of PathName: %s has a null texcoord srv."), LODIndex, *ComponentPathName);
							}
							*UniformBufferPtr = CreateLocalVFUniformBuffer(LocalVF, LODIndex, VertexBuffer, 0, 0);
						});
				}
			}
		}
	}

	// Gather the materials applied to the LOD.
	Sections.Empty(InSections.Num());
	for (int32 SectionIndex = 0; SectionIndex < InSections.Num(); SectionIndex++)
	{
		const FStaticMeshSection& Section = InSections[SectionIndex];
		FSectionInfo SectionInfo;

		// Determine the material applied to this element of the LOD.
		IMaterial* Material = InProxyDesc.GetMaterial(Section.MaterialIndex, /*bDoingNaniteMaterialAudit*/ false, /*bIgnoreNaniteOverrideMaterials*/ true);
#if WITH_EDITORONLY_DATA
		SectionInfo.MaterialIndex = Section.MaterialIndex;
#endif

		// Sections are built with a resolved asset; substitute otherwise.
		if (Material == nullptr || Material->GetSourceAsset() == nullptr)
		{
			Material = UMaterial::GetDefaultMaterial(MD_Surface);
		}

		SectionInfo.MaterialProxy = Material->GetRenderProxy();

		// Per-section selection for the editor.
#if WITH_EDITORONLY_DATA
		if (GIsEditor)
		{
			if (InProxyDesc.SelectedEditorMaterial >= 0)
			{
				SectionInfo.bSelected = (InProxyDesc.SelectedEditorMaterial == Section.MaterialIndex);
			}
			else
			{
				SectionInfo.bSelected = (InProxyDesc.SelectedEditorSection == SectionIndex);
			}
		}
#endif

		// Store the element info.
		Sections.Add(SectionInfo);
	}
}

#endif

void FSceneProxy::DrawStaticElements(FStaticPrimitiveDrawInterface* PDI)
{
	const FLightCacheInterface* LCI = &MeshInfo;
	DrawStaticElementsInternal(PDI, LCI);
}

void FSceneProxy::GetDynamicMeshElements(const TArray<const FSceneView*>& Views, const FSceneViewFamily& ViewFamily, uint32 VisibilityMap, FMeshElementCollector& Collector) const
{
	// Nanite only has dynamic relevance for certain debug modes
#if NANITE_ENABLE_DEBUG_RENDERING
	LLM_SCOPE_BYTAG(Nanite);
	QUICK_SCOPE_CYCLE_COUNTER(STAT_NaniteSceneProxy_GetMeshElements);

	const FEngineShowFlags& EngineShowFlags = ViewFamily.EngineShowFlags;

	bool bDrawSimpleCollision = false, bDrawComplexCollision = false;
	const bool bInCollisionView = IsCollisionView(EngineShowFlags, bDrawSimpleCollision, bDrawComplexCollision);

	{
		using namespace UE::MeshComponentDebugRender;

		FStaticMeshCollisionContext Ctx;
		Ctx.Proxy = this;
		Ctx.Views = &Views;
		Ctx.ViewFamily = &ViewFamily;
		Ctx.VisibilityMap = VisibilityMap;
		Ctx.Collector = &Collector;

		Ctx.StaticMesh = StaticMesh;
		Ctx.RenderData = RenderData;
		Ctx.BodySetup = BodySetup;
		Ctx.CollisionTraceFlag = CollisionTraceFlag;
		Ctx.LODForCollision = LODForCollision;
		Ctx.NumMeshBatchesForComplex = 1;

		Ctx.bInCollisionView = bInCollisionView;
		Ctx.bDrawSimpleCollision = bDrawSimpleCollision;
		Ctx.bDrawComplexCollision = bDrawComplexCollision;
		Ctx.bDrawMeshCollisionIfComplex = bDrawMeshCollisionIfComplex;
		Ctx.bDrawMeshCollisionIfSimple = bDrawMeshCollisionIfSimple;

		// Nanite's mesh-batch fallback path has no instance vertex factory, so the complex-collision
		// draw must override PrimitiveUniformBufferResource per instance to render all of them.
		// Callers that rely on GPUScene per-instance payload data (e.g. spline meshes, whose
		// deformation params live in the instance payload extension) must opt out, since the
		// per-instance dynamic primitive uniform buffer override would strip that payload.
		Ctx.bComplexCollisionIteratesInstances = !bUsesInstancePayloadExtension;
	
		DrawStaticMeshCollision(
			Ctx,
			[this](int32 LODIndex, int32 SectionIndex, FMaterialRenderProxy* Material, FMeshBatch& OutMesh) -> bool
			{
				return GetCollisionMeshElement(LODIndex, /*BatchIndex=*/0, SectionIndex, SDPG_World, Material, OutMesh);
			});

		for (int32 ViewIndex = 0; ViewIndex < Views.Num(); ++ViewIndex)
		{
			if ((VisibilityMap & (1u << ViewIndex)) == 0)
			{
				continue;
			}

			if (EngineShowFlags.As<FDebugShowFlags>().MassProperties && DebugMassData.Num() > 0)
			{
				DebugMassData[0].DrawDebugMass(Collector.GetPDI(ViewIndex), FTransform(GetLocalToWorld()));
			}

			if (EngineShowFlags.As<FPrimitiveShowFlags>().StaticMeshes)
			{
				RenderBounds(Collector.GetPDI(ViewIndex), EngineShowFlags, GetBounds(), !Owner || IsSelected());
			}

		#if !(UE_BUILD_SHIPPING || UE_BUILD_TEST)
			if (EngineShowFlags.As<FVisualizeShowFlags>().VisualizeInstanceUpdates && InstanceDataSceneProxy)
			{
				InstanceDataSceneProxy->DebugDrawInstanceChanges(Collector.GetPDI(ViewIndex), EngineShowFlags.As<FEditorShowFlags>().Game ? SDPG_World : SDPG_Foreground);
			}
		#endif
		}
	}
#endif // NANITE_ENABLE_DEBUG_RENDERING
}

void FSceneProxy::GetPreSkinnedLocalBounds(FBoxSphereBounds& OutBounds) const
{
	OutBounds = StaticMeshBounds;
}

#if NANITE_ENABLE_DEBUG_RENDERING

bool FSceneProxy::GetCollisionMeshElement(
	int32 LODIndex,
	int32 BatchIndex,
	int32 SectionIndex,
	uint8 InDepthPriorityGroup,
	const FMaterialRenderProxy* RenderProxy,
	FMeshBatch& OutMeshBatch) const
{
	const FFallbackLODInfo& ProxyLODInfo = FallbackLODs[LODIndex];

	UE::MeshComponentDebugRender::FCollisionMeshElementBuildContext Ctx;
	Ctx.LOD                          = &RenderData->LODResources[LODIndex];
	Ctx.VFs                          = &UE::StaticMesh::GetLODVertexFactories(*RenderData)[LODIndex];
	Ctx.OverrideColorVertexBuffer    = ProxyLODInfo.OverrideColorVertexBuffer;
	Ctx.OverrideColorVFUniformBuffer = ProxyLODInfo.OverrideColorVFUniformBuffer.GetReference();
	Ctx.LCI                          = &MeshInfo;
	Ctx.LODIndex                     = LODIndex;
	Ctx.SectionIndex                 = SectionIndex;
	Ctx.DepthPriorityGroup           = InDepthPriorityGroup;
	Ctx.HierarchicalLODIndex         = 0;
	Ctx.bReverseCulling              = IsReversedCullingNeeded(/*bUseReversedIndices=*/false);
	Ctx.MaterialRenderProxy          = RenderProxy;

	if (!UE::MeshComponentDebugRender::BuildCollisionMeshElement(Ctx, OutMeshBatch))
	{
		return false;
	}

	// Nanite-specific screen-size handling: honors ForcedLodModel and uses RenderData->ScreenSize
	// directly rather than the FStaticMeshSceneProxy helper.
	FMeshBatchElement& OutMeshBatchElement = OutMeshBatch.Elements[0];
	if (ForcedLodModel > 0)
	{
		OutMeshBatch.bDitheredLODTransition = false;
		OutMeshBatchElement.MaxScreenSize = 0.0f;
		OutMeshBatchElement.MinScreenSize = -1.0f;
	}
	else
	{
		OutMeshBatch.bDitheredLODTransition = false;
		OutMeshBatchElement.MaxScreenSize = RenderData->ScreenSize[LODIndex].GetValue();
		OutMeshBatchElement.MinScreenSize = 0.0f;
		if (LODIndex < MAX_STATIC_MESH_LODS - 1)
		{
			OutMeshBatchElement.MinScreenSize = RenderData->ScreenSize[LODIndex + 1].GetValue();
		}
	}

	return true;
}

#endif

bool FSceneProxy::GetInstanceDrawDistanceMinMax(FVector2f& OutDistanceMinMax) const
{
	if (EndCullDistance > 0)
	{
		OutDistanceMinMax = FVector2f(float(MinDrawDistance), float(EndCullDistance));
		return true;
	}
	else
	{
		OutDistanceMinMax = FVector2f(0.0f);
		return false;
	}
}

bool FSceneProxy::GetInstanceWorldPositionOffsetDisableDistance(float& OutWPODisableDistance) const
{
	OutWPODisableDistance = float(InstanceWPODisableDistance);
	return InstanceWPODisableDistance != 0;
}

void FSceneProxy::SetWorldPositionOffsetDisableDistance_GameThread(int32 NewValue)
{
	ENQUEUE_RENDER_COMMAND(CmdSetWPODisableDistance)(
		[this, NewValue](FRHICommandList&)
		{
			const bool bUpdatePrimitiveData = InstanceWPODisableDistance != NewValue;
			const bool bUpdateDrawCmds = bUpdatePrimitiveData && (InstanceWPODisableDistance == 0 || NewValue == 0);

			if (bUpdatePrimitiveData)
			{
				InstanceWPODisableDistance = NewValue;
				GetScene().RequestUniformBufferUpdate(*GetPrimitiveSceneInfo());
				GetScene().RequestGPUSceneUpdate(*GetPrimitiveSceneInfo(), EPrimitiveDirtyState::ChangedOther);
				if (bUpdateDrawCmds)
				{
					GetRendererModule().RequestStaticMeshUpdate(GetPrimitiveSceneInfo());
				}
			}
		});
}

void FSceneProxy::SetInstanceCullDistance_RenderThread(float InStartCullDistance, float InEndCullDistance)
{
	EndCullDistance = InEndCullDistance;
}

FInstanceDataUpdateTaskInfo *FSceneProxy::GetInstanceDataUpdateTaskInfo() const
{
	return InstanceDataSceneProxy ? InstanceDataSceneProxy->GetUpdateTaskInfo() : nullptr;
}

#if RHI_RAYTRACING

FRayTracingWPOInputs FSceneProxy::GetRayTracingWPOInputs(bool bEvaluateWorldPositionOffsetInRayTracing) const
{
	const int32 RayTracingClampedMinLOD = RenderData->RayTracingProxy->bUsingRenderingLODs ? ClampedMinLOD : 0;

	const bool bIsInstancedMesh = InstanceDataSceneProxy.IsValid();

	FRayTracingWPOInputs WPOInputs;
	WPOInputs.bInstanced = bIsInstancedMesh;
	WPOInputs.bNaniteProxyMesh = true;
	WPOInputs.bMaterialsUseWorldPositionOffset = CombinedMaterialRelevance.bUsesWorldPositionOffset;
	WPOInputs.bEvaluateWorldPositionOffset = bEvaluateWorldPositionOffset;
	WPOInputs.bEvaluateWorldPositionOffsetInRayTracing = bEvaluateWorldPositionOffsetInRayTracing;
	WPOInputs.bHasValidRayTracingGeometry = RenderData->RayTracingProxy->LODs[RayTracingClampedMinLOD].VertexBuffers->StaticMeshVertexBuffer.GetNumVertices() > 0;

	return WPOInputs;
}

#endif // RHI_RAYTRACING

void FSceneProxy::SetEvaluateWorldPositionOffsetInRayTracing(FRHICommandListBase& RHICmdList, bool bEvaluate)
{
#if RHI_RAYTRACING
	if (!bSupportRayTracing)
	{
		return;
	}

	const FRayTracingWPOConfig WPOConfig = ResolveRayTracingWPOConfig(GetRayTracingWPOInputs(bEvaluate));

	bHasRayTracingRepresentation = WPOConfig.bHasRayTracingRepresentation;

	if (!bDynamicRayTracingGeometry && WPOConfig.bDynamicRayTracingGeometry)
	{
		bDynamicRayTracingGeometry = true;
		CreateDynamicRayTracingGeometries(RHICmdList);
	}
	else if (bDynamicRayTracingGeometry && !WPOConfig.bDynamicRayTracingGeometry)
	{
		ReleaseDynamicRayTracingGeometries();
		bDynamicRayTracingGeometry = false;
	}

	GetScene().UpdateCachedRayTracingState(this);
#endif
}

#if RHI_RAYTRACING
bool FSceneProxy::HasRayTracingRepresentation() const
{
	// TODO: check CVarRayTracingNaniteProxyMeshes here instead of during GetRayTracingPrimitiveFlags(...)
	// would avoid unnecessarily including proxy in Lumen Scene
	return bHasRayTracingRepresentation;
}

int32 FSceneProxy::GetFirstValidRaytracingGeometryLODIndex(ERayTracingMode RayTracingMode, bool bForDynamicUpdate) const
{
	if (RayTracingMode != ERayTracingMode::Fallback)
	{
		checkf(!bForDynamicUpdate, TEXT("Nanite Ray Tracing is not compatible with dynamic BLAS update."));

		// NaniteRayTracing always uses LOD0
		return 0;
	}

	FStaticMeshRayTracingProxyLODArray& RayTracingLODs = RenderData->RayTracingProxy->LODs;

	const int32 NumLODs = RayTracingLODs.Num();

	int32 RayTracingMinLOD = RenderData->RayTracingProxy->bUsingRenderingLODs ? RenderData->GetCurrentFirstLODIdx(ClampedMinLOD) : 0;
	int32 RayTracingLODBias = CVarRayTracingNaniteProxyMeshesLODBias.GetValueOnRenderThread();

#if WITH_EDITOR
	if (RenderData->RayTracingProxy->PreviewLODLevel >= 0)
	{
		RayTracingMinLOD = FMath::Max(RayTracingMinLOD, RenderData->RayTracingProxy->PreviewLODLevel);
		RayTracingLODBias = 0;
	}
#endif // WITH_EDITOR

	// TODO: take LOD bias into account when managing BLAS residency
	RayTracingMinLOD = FMath::Clamp(RayTracingMinLOD + RayTracingLODBias, RayTracingMinLOD, NumLODs - 1);

	// find the first valid RT geometry index
	for (int32 LODIndex = RayTracingMinLOD; LODIndex < NumLODs; ++LODIndex)
	{
		const FRayTracingGeometry& RayTracingGeometry = *RayTracingLODs[LODIndex].RayTracingGeometry;
		if (bForDynamicUpdate)
		{
			if (RenderData->RayTracingProxy->bUsingRenderingLODs || RayTracingLODs[LODIndex].bBuffersInlined || RayTracingLODs[LODIndex].AreBuffersStreamedIn())
			{
				return LODIndex;
			}
			
		}
		else if (RayTracingGeometry.IsValid() && !RayTracingGeometry.IsEvicted() && !RayTracingGeometry.HasPendingBuildRequest())
		{
			return LODIndex;
		}
	}

	return INDEX_NONE;
}

void FSceneProxy::SetupFallbackRayTracingMaterials(int32 LODIndex, TArray<FMeshBatch>& OutMaterials) const
{
	const FStaticMeshRayTracingProxyLOD& LOD = RenderData->RayTracingProxy->LODs[LODIndex];
	const FStaticMeshVertexFactories& VFs = UE::StaticMesh::GetRayTracingLODVertexFactories(*RenderData)[LODIndex];

	const FFallbackLODInfo& FallbackLODInfo = RayTracingFallbackLODs[LODIndex];

	OutMaterials.SetNum(FallbackLODInfo.Sections.Num());

	for (int32 SectionIndex = 0; SectionIndex < OutMaterials.Num(); ++SectionIndex)
	{
		const FStaticMeshSection& Section = (*LOD.Sections)[SectionIndex];
		const FFallbackLODInfo::FSectionInfo& SectionInfo = FallbackLODInfo.Sections[SectionIndex];

		FMeshBatch& MeshBatch = OutMaterials[SectionIndex];
		FMeshBatchElement& MeshBatchElement = MeshBatch.Elements[0];

		MeshBatch.Type = PT_TriangleList;
		MeshBatchElement.IndexBuffer = LOD.IndexBuffer;
		MeshBatchElement.FirstIndex = Section.FirstIndex;
		MeshBatchElement.NumPrimitives = Section.NumTriangles;

		MeshBatch.VertexFactory = &VFs.VertexFactory;
		MeshBatchElement.VertexFactoryUserData = VFs.VertexFactory.GetUniformBuffer();

		MeshBatchElement.MinVertexIndex = Section.MinVertexIndex;
		MeshBatchElement.MaxVertexIndex = Section.MaxVertexIndex;

		MeshBatch.MaterialRenderProxy = SectionInfo.MaterialProxy;
		MeshBatch.bWireframe = false;
		MeshBatch.SegmentIndex = SectionIndex;
		MeshBatch.LODIndex = 0; // CacheRayTracingPrimitive(...) currently assumes that primitives with CacheInstances flag only cache mesh commands for one LOD
		MeshBatch.CastRayTracedShadow = Section.bCastShadow && CastsDynamicShadow(); // Relying on BuildInstanceMaskAndFlags(...) to check Material.CastsRayTracedShadows()
		MeshBatch.bForceTwoSidedInRayTracing = (Resources->VoxelMaterialsMask & (1ull << Section.MaterialIndex)) != 0;

		MeshBatchElement.PrimitiveUniformBufferResource = &GIdentityPrimitiveUniformBuffer;
	}
}

void FSceneProxy::CreateDynamicRayTracingGeometries(FRHICommandListBase& RHICmdList)
{
	check(bDynamicRayTracingGeometry);
	check(DynamicRayTracingGeometries.IsEmpty());

	FStaticMeshRayTracingProxyLODArray& RayTracingLODs = RenderData->RayTracingProxy->LODs;

	DynamicRayTracingGeometries.AddDefaulted(RayTracingLODs.Num());

	const int32 RayTracingMinLOD = RenderData->RayTracingProxy->bUsingRenderingLODs ? ClampedMinLOD : 0;

	for (int32 LODIndex = RayTracingMinLOD; LODIndex < RayTracingLODs.Num(); LODIndex++)
	{
		FRayTracingGeometryInitializer Initializer = RayTracingLODs[LODIndex].RayTracingGeometry->GetInitializer();
		for (FRayTracingGeometrySegment& Segment : Initializer.Segments)
		{
			Segment.VertexBuffer = nullptr;
		}
		Initializer.bAllowUpdate = true;
		Initializer.bFastBuild = true;

		DynamicRayTracingGeometries[LODIndex].SetInitializer(MoveTemp(Initializer));
		DynamicRayTracingGeometries[LODIndex].InitResource(RHICmdList);
	}
}

void FSceneProxy::ReleaseDynamicRayTracingGeometries()
{
	checkf(DynamicRayTracingGeometries.IsEmpty() || bDynamicRayTracingGeometry, TEXT("Proxy shouldn't have DynamicRayTracingGeometries since bDynamicRayTracingGeometry is false."));

	for (auto& Geometry : DynamicRayTracingGeometries)
	{
		Geometry.ReleaseResource();
	}

	DynamicRayTracingGeometries.Empty();
}

void FSceneProxy::GetDynamicRayTracingInstances(FRayTracingInstanceCollector& Collector)
{
	if (CVarRayTracingNaniteProxyMeshes.GetValueOnRenderThread() == 0)
	{
		return;
	}

	return GetDynamicRayTracingInstances_Internal(Collector, nullptr, true);
}

void FSceneProxy::GetDynamicRayTracingInstances_Internal(FRayTracingInstanceCollector& Collector, FRWBuffer* DynamicVertexBuffer, bool bUpdateRayTracingGeometry)
{
#if DO_CHECK
	// TODO: Once workaround below is removed we should check bDynamicRayTracingGeometry here 
	if (!ensureMsgf(IsRayTracingRelevant() && bSupportRayTracing && bHasRayTracingRepresentation,
		TEXT("Nanite::FSceneProxy::GetDynamicRayTracingInstances(...) should only be called for proxies using dynamic raytracing geometry. ")
		TEXT("Ray tracing primitive gathering code may be wrong.")))
	{
		return;
	}
#endif

	// Workaround: SetEvaluateWorldPositionOffsetInRayTracing(...) calls UpdateCachedRayTracingState(...)
	// however the update only happens after gathering relevant ray tracing primitives
	// so ERayTracingPrimitiveFlags::Dynamic is set for one frame after the WPO evaluation is disabled.
	if (!bDynamicRayTracingGeometry)
	{
		return;
	}	

	checkf(!DynamicRayTracingGeometries.IsEmpty(), TEXT("Proxy should have entries in DynamicRayTracingGeometries when using the GetDynamicRayTracingInstances() code path."));

	TConstArrayView<const FSceneView*> Views = Collector.GetViews();
	const uint32 VisibilityMap = Collector.GetVisibilityMap();

	// RT geometry will be generated based on first active view and then reused for all other views
	// TODO: Expose a way for developers to control whether to reuse RT geometry or create one per-view
	const int32 FirstActiveViewIndex = FMath::CountTrailingZeros(VisibilityMap);
	checkf(Views.IsValidIndex(FirstActiveViewIndex), TEXT("There should be at least one active view when calling GetDynamicRayTracingInstances(...)."));

	// TODO: Support ERayTracingMode::StreamOut. Currently always uses fallback for splines or when WPO is enabled

	bool bUseDynamicGeometry = bSplineMesh;

	for (int32 ViewIndex = 0; ViewIndex < Views.Num(); ViewIndex++)
	{
		if ((VisibilityMap & (1 << ViewIndex)) == 0)
		{
			continue;
		}

		const FSceneView& SceneView = *Views[ViewIndex];
		const FVector ViewCenter = SceneView.ViewMatrices.GetViewOrigin();

		bUseDynamicGeometry |= ShouldStaticMeshEvaluateWPOInRayTracing(ViewCenter, GetBounds());
	}

	if (bUseDynamicGeometry && !RenderData->RayTracingProxy->bUsingRenderingLODs)
	{
		// when using WPO, need to mark the geometry group as referenced since VB/IB need to be streamed-in 
		// TODO: Support streaming only buffers when using dynamic geometry
		Collector.AddReferencedGeometryGroupForDynamicUpdate(RenderData->RayTracingGeometryGroupHandle);
	}

	int32 ValidLODIndex = INDEX_NONE;

	// find the first valid RT geometry index

	if(bUseDynamicGeometry)
	{
		ValidLODIndex = GetFirstValidRaytracingGeometryLODIndex(ERayTracingMode::Fallback, /*bForDynamicUpdate*/ true);

		if (ValidLODIndex == INDEX_NONE)
		{
			// if none of the LODs have buffers ready for dynamic BLAS update, fallback to static BLAS
			bUseDynamicGeometry = false;
		}
	}

	if (!bUseDynamicGeometry)
	{
		ValidLODIndex = GetFirstValidRaytracingGeometryLODIndex(ERayTracingMode::Fallback, /*bForDynamicUpdate*/ false);
	}

	if (ValidLODIndex == INDEX_NONE)
	{
		// if none of the LODs have the data necessary for ray tracing, skip adding instances
		// referenced geometries were still added to Collector so ray tracing geometry manager will try to stream-in necessary data
		return;
	}

	FStaticMeshRayTracingProxyLOD& RayTracingLOD = RenderData->RayTracingProxy->LODs[ValidLODIndex];

	FRayTracingGeometry* DynamicRayTracingGeometry = nullptr;

	if (bUseDynamicGeometry)
	{
		if (!ensure(DynamicRayTracingGeometries.IsValidIndex(ValidLODIndex)))
		{
			return;
		}

		DynamicRayTracingGeometry = &DynamicRayTracingGeometries[ValidLODIndex];

		const bool bNeedsUpdate = bUpdateRayTracingGeometry
			|| (DynamicRayTracingGeometry->DynamicGeometrySharedBufferGenerationID != FRayTracingGeometry::NonSharedVertexBuffers) // was using shared VB but won't use it anymore so update once
			|| !DynamicRayTracingGeometry->IsValid()
			|| DynamicRayTracingGeometry->IsEvicted()
			|| DynamicRayTracingGeometry->GetRequiresBuild();

		bUpdateRayTracingGeometry = bNeedsUpdate;
	}

	// Setup a new instance
	FRayTracingInstance RayTracingInstance;

	// A single dynamic geometry is built for the whole proxy, so all of its instances share one BLAS and world position offset is only evaluated once.
	RayTracingInstance.Geometry = bUseDynamicGeometry ? DynamicRayTracingGeometry : RayTracingLOD.RayTracingGeometry;

	check(RayTracingInstance.Geometry->IsInitialized());

	const int32 NumInstances = GetInstanceDataHeader().NumInstances;
	RayTracingInstance.NumTransforms = NumInstances;

	const int32 NumRayTracingMaterialEntries = RayTracingFallbackLODs[ValidLODIndex].Sections.Num();

	// Setup the cached materials again when the LOD changes
	if (NumRayTracingMaterialEntries != CachedRayTracingMaterials.Num() || ValidLODIndex != CachedRayTracingMaterialsLODIndex)
	{
		CachedRayTracingMaterials.Reset();

		SetupFallbackRayTracingMaterials(ValidLODIndex, CachedRayTracingMaterials);
		CachedRayTracingMaterialsLODIndex = ValidLODIndex;
	}

	RayTracingInstance.MaterialsView = CachedRayTracingMaterials;

	if (bUseDynamicGeometry && bUpdateRayTracingGeometry)
	{
		const uint32 NumVertices = RayTracingLOD.VertexBuffers->PositionVertexBuffer.GetNumVertices();

		FRayTracingDynamicGeometryUpdateParams UpdateParams;
		UpdateParams.MeshBatchesView = CachedRayTracingMaterials;
		UpdateParams.NumVertices = NumVertices;
		UpdateParams.VertexBufferSize = NumVertices * (uint32)sizeof(FVector3f);
		UpdateParams.NumTriangles = DynamicRayTracingGeometry->GetInitializer().TotalPrimitiveCount;
		UpdateParams.Geometry = DynamicRayTracingGeometry;
		UpdateParams.Buffer = DynamicVertexBuffer;

		Collector.AddRayTracingGeometryUpdate(FirstActiveViewIndex, MoveTemp(UpdateParams));
	}

	for (int32 ViewIndex = 0; ViewIndex < Views.Num(); ViewIndex++)
	{
		if ((VisibilityMap & (1 << ViewIndex)) == 0)
		{
			continue;
		}

		Collector.AddRayTracingInstance(ViewIndex, RayTracingInstance);
	}
}

ERayTracingPrimitiveFlags FSceneProxy::GetRayTracingPrimitiveFlags()
{
	if (CVarRayTracingNaniteProxyMeshes.GetValueOnRenderThread() == 0)
	{
		return ERayTracingPrimitiveFlags::Exclude;
	}

	if (bDynamicRayTracingGeometry)
	{
		// Skip Nanite implementation and use base implementation instead
		return Super::GetRayTracingPrimitiveFlags();
	}

	if (!HasRayTracingRepresentation())
	{
		return ERayTracingPrimitiveFlags::Exclude;
	}

	if (!(IsVisibleInRayTracing() && ShouldRenderInMainPass() && (IsDrawnInGame() || AffectsIndirectLightingWhileHidden()|| CastsHiddenShadow())) && !IsRayTracingFarField())
	{
		return ERayTracingPrimitiveFlags::Exclude;
	}

	static const auto RayTracingStaticMeshesCVar = IConsoleManager::Get().FindTConsoleVariableDataInt(TEXT("r.RayTracing.Geometry.StaticMeshes"));

	if (RayTracingStaticMeshesCVar && RayTracingStaticMeshesCVar->GetValueOnRenderThread() <= 0)
	{
		return ERayTracingPrimitiveFlags::Exclude;
	}

	static const auto RayTracingISMCVar = IConsoleManager::Get().FindTConsoleVariableDataInt(TEXT("r.RayTracing.Geometry.InstancedStaticMeshes"));

	if (bIsInstancedStaticMesh && RayTracingISMCVar && RayTracingISMCVar->GetValueOnRenderThread() <= 0)
	{
		return ERayTracingPrimitiveFlags::Exclude;
	}

	static const auto RayTracingHISMCVar = IConsoleManager::Get().FindTConsoleVariableDataInt(TEXT("r.RayTracing.Geometry.HierarchicalInstancedStaticMesh"));

	if (bIsHierarchicalInstancedStaticMesh && RayTracingHISMCVar && RayTracingHISMCVar->GetValueOnRenderThread() <= 0)
	{
		return ERayTracingPrimitiveFlags::Exclude;
	}

	static const auto RayTracingLandscapeGrassCVar = IConsoleManager::Get().FindTConsoleVariableDataInt(TEXT("r.RayTracing.Geometry.LandscapeGrass"));

	if (bIsLandscapeGrass && RayTracingLandscapeGrassCVar && RayTracingLandscapeGrassCVar->GetValueOnRenderThread() <= 0)
	{
		return ERayTracingPrimitiveFlags::Exclude;
	}

	if (IsFirstPerson())
	{
		// First person primitives are currently not supported in raytracing as this kind of geometry only makes sense from the camera's point of view.
		return ERayTracingPrimitiveFlags::Exclude;
	}

	const ERayTracingMode NaniteRayTracingMode = GetRayTracingMode();
	const bool bIsRayTracingFarField = IsRayTracingFarField();

	// try and find the first valid RT geometry index
	const int32 ValidLODIndex = GetFirstValidRaytracingGeometryLODIndex(NaniteRayTracingMode);
	if (ValidLODIndex == INDEX_NONE)
	{
		// Use Skip rather than Exclude so the primitive drives reference based residency.
		ERayTracingPrimitiveFlags ResultFlags = ERayTracingPrimitiveFlags::Skip;

		if (bIsRayTracingFarField)
		{
			ResultFlags |= ERayTracingPrimitiveFlags::FarField;
		}

		return ResultFlags;
	}

	// setup the flags
	ERayTracingPrimitiveFlags ResultFlags = ERayTracingPrimitiveFlags::CacheInstances;

	if (bIsRayTracingFarField)
	{
		ResultFlags |= ERayTracingPrimitiveFlags::FarField;
	}

	return ResultFlags;
}

// Local helper to get NumInstanceSceneDataEntries
static int32 GetNumInstanceSceneDataEntries(const FSceneInterface& Scene, const FPrimitiveSceneInfo* PrimitiveSceneInfo)
{
	const FScenePrimitiveDataEngine& SceneData = Scene.GetPrimitiveData();
	SceneData::FPrimitiveId ScenePrimitiveId = PrimitiveSceneInfo->GetSceneDataId();
	const FInstanceDataAllocation& InstanceDataAllocation = SceneData.InstanceDataAllocations[ScenePrimitiveId];
	return InstanceDataAllocation.NumInstanceSceneDataEntries;
}

void FSceneProxy::GetStaticRayTracingInstances(FStaticRayTracingInstances& OutRayTracingInstances)
{
	const ERayTracingMode NaniteRayTracingMode = GetRayTracingMode();
	const bool bUsingNaniteRayTracing = NaniteRayTracingMode != ERayTracingMode::Fallback;

	// try and find the first valid RT geometry index
	const int32 ValidLODIndex = GetFirstValidRaytracingGeometryLODIndex(NaniteRayTracingMode);
	if (ValidLODIndex == INDEX_NONE)
	{
		return;
	}

	FStaticRayTracingInstancesLOD& StaticRayTracingInstancesLOD = OutRayTracingInstances.LODs.AddDefaulted_GetRef();

	const FRayTracingGeometry* StaticRayTracingGeometry = nullptr;
	TArray<FMeshBatch> RayTracingMaterials;
	if (bUsingNaniteRayTracing)
	{
		StaticRayTracingGeometry = nullptr;

		SetupRayTracingMaterials(RayTracingMaterials);
	}
	else
	{
		FStaticMeshRayTracingProxyLODArray& RayTracingLODs = RenderData->RayTracingProxy->LODs;
		StaticRayTracingGeometry = RayTracingLODs[ValidLODIndex].RayTracingGeometry;

		SetupFallbackRayTracingMaterials(ValidLODIndex, RayTracingMaterials);
	}

	if (RayTracingMaterials.IsEmpty())
	{
		return; // don't output an instance if it has no materials
	}

	FRayTracingInstance& RayTracingInstance = StaticRayTracingInstancesLOD.Instances.AddDefaulted_GetRef();
	RayTracingInstance.Geometry = StaticRayTracingGeometry;
	RayTracingInstance.Materials = MoveTemp(RayTracingMaterials);
	// Instance transforms are copied from GPUScene while building ray tracing instance buffer.
	RayTracingInstance.NumTransforms = GetNumInstanceSceneDataEntries(GetScene(), GetPrimitiveSceneInfo());
}

RayTracing::FGeometryGroupHandle FSceneProxy::GetRayTracingGeometryGroupHandle() const
{
	check(IsInRenderingThread() || IsInParallelRenderingThread());
	return RenderData->RayTracingGeometryGroupHandle;
}

#endif // RHI_RAYTRACING

#if RHI_RAYTRACING || NANITE_ENABLE_DEBUG_RENDERING

bool FSceneProxy::IsReversedCullingNeeded(bool bUseReversedIndices) const
{
	// Use != to ensure consistent face directions between negatively and positively scaled primitives
	// NOTE: This is only used debug draw mesh elements
	// (Nanite determines cull mode on the GPU. See ReverseWindingOrder() in NaniteRasterizer.usf)
	const bool bReverseNeeded = IsCullingReversedByComponent() != IsLocalToWorldDeterminantNegative();
	return bReverseNeeded && !bUseReversedIndices;
}

#endif

FResourceMeshInfo FSceneProxy::GetResourceMeshInfo() const
{
	FResourceMeshInfo OutInfo;

	OutInfo.NumClusters = Resources->NumClusters;
	OutInfo.NumNodes = Resources->NumHierarchyNodes;
	OutInfo.NumVertices = Resources->NumInputVertices;
	OutInfo.NumTriangles = Resources->NumInputTriangles;
	OutInfo.NumCurves = Resources->NumInputCurves;
	OutInfo.NumMaterials = MaterialMaxIndex + 1;
	OutInfo.DebugName = StaticMesh->GetFName();

	OutInfo.NumResidentClusters = Resources->NumResidentClusters;
	OutInfo.MaxRayTracingCutClusters = Resources->MaxRayTracingCutClusters;
	OutInfo.MaxRayTracingCutClustersPerAssemblyPart = Resources->MaxRayTracingCutClustersPerAssemblyPart;
	OutInfo.AssemblyPartFirstTransforms = Resources->AssemblyPartFirstTransforms;

	OutInfo.NumAssemblyTransforms = Resources->NumAssemblyTransforms;
	OutInfo.bAssembly = Resources->NumAssemblyTransforms > 0;

	{
		const uint32 FirstLODIndex = 0; // Only data from LOD0 is used.
		const FStaticMeshLODResources& MeshResources = RenderData->LODResources[FirstLODIndex];
		const FStaticMeshSectionArray& MeshSections = MeshResources.Sections;

		OutInfo.NumSegments = MeshSections.Num();

		OutInfo.SegmentMapping.Init(INDEX_NONE, MaterialMaxIndex + 1);

		for (int32 SectionIndex = 0; SectionIndex < MeshSections.Num(); ++SectionIndex)
		{
			const FStaticMeshSection& MeshSection = MeshSections[SectionIndex];
			OutInfo.SegmentMapping[MeshSection.MaterialIndex] = SectionIndex;
		}
	}

	return MoveTemp(OutInfo);
}

FResourcePrimitiveInfo FSceneProxy::GetResourcePrimitiveInfo() const
{
	return FResourcePrimitiveInfo(*Resources);
}

const FCardRepresentationData* FSceneProxy::GetMeshCardRepresentation() const
{
	return CardRepresentationData;
}

void FSceneProxy::GetDistanceFieldAtlasData(const FDistanceFieldVolumeData*& OutDistanceFieldData, float& SelfShadowBias) const
{
	OutDistanceFieldData = DistanceFieldData;
	SelfShadowBias = DistanceFieldSelfShadowBias;
}

bool FSceneProxy::HasDistanceFieldRepresentation() const
{
	return CastsDynamicShadow() && AffectsDistanceFieldLighting() && DistanceFieldData;
}

int32 FSceneProxy::GetLightMapCoordinateIndex() const
{
	const int32 LightMapCoordinateIndex = StaticMesh != nullptr ? StaticMesh->GetPartial<FStaticMeshEngineData>().GetLightMapCoordinateIndex() : INDEX_NONE;
	return LightMapCoordinateIndex;
}

bool FSceneProxy::IsCollisionView(const FEngineShowFlags& EngineShowFlags, bool& bDrawSimpleCollision, bool& bDrawComplexCollision) const
{
#if NANITE_ENABLE_DEBUG_RENDERING
	return UE::MeshComponentDebugRender::IsCollisionView(*this, EngineShowFlags, CollisionTraceFlag, CollisionResponse, bDrawSimpleCollision, bDrawComplexCollision);
#else
	bDrawSimpleCollision = bDrawComplexCollision = false;
	return EngineShowFlags.As<FViewModeShowFlags>().CollisionVisibility || EngineShowFlags.As<FViewModeShowFlags>().CollisionPawn;
#endif
}

uint32 FSceneProxy::GetMemoryFootprint() const
{
	return sizeof( *this ) + GetAllocatedSize();
}

FSkinnedSceneProxy::FSkinnedSceneProxy(const FMaterialAudit& MaterialAudit, const USkinnedMeshComponent* InComponent, FSkeletalMeshRenderData* InRenderData, bool bAllowScaling)
: FSkinnedSceneProxy(MaterialAudit, FSkinnedMeshSceneProxyDesc(InComponent), InRenderData, bAllowScaling)
{
}

FSkinnedSceneProxy::FSkinnedSceneProxy(
	const FMaterialAudit& MaterialAudit,
	const FSkinnedMeshSceneProxyDesc& InMeshDesc,
	FSkeletalMeshRenderData* InRenderData,
	bool bAllowScaling
)
: FSceneProxyBase(InMeshDesc)
, Resources(InRenderData->NaniteResourcesPtr.Get())
, MeshObject(InMeshDesc.MeshObject)
, SkinnedAsset(InMeshDesc.GetSkinnedAsset())
, SceneExtensionProxy(MeshObject->CreateSceneExtensionProxy(SkinnedAsset, bAllowScaling))
, RenderData(InRenderData)
, NumLODs(RenderData->LODRenderData.Num())
#if !(UE_BUILD_SHIPPING || UE_BUILD_TEST)
, DebugDrawColor(InMeshDesc.GetDebugDrawColor())
, bDrawDebugSkeleton(InMeshDesc.ShouldDrawDebugSkeleton())
#endif
{
	LLM_SCOPE_BYTAG(Nanite);

	check(MeshObject->IsNaniteMesh());

	// This should always be valid.
	checkSlow(Resources && Resources->PageStreamingStates.Num() > 0);

	SetWireframeColor(InMeshDesc.GetWireframeColor());

	bEvaluateWorldPositionOffset = InMeshDesc.EvaluateWorldPositionOffset();
	InstanceWPODisableDistance = static_cast<uint32>(FMath::Max(0, InMeshDesc.WorldPositionOffsetDisableDistance));

	// Skinning is supported by this proxy
	bSkinnedMesh = true;

	if (bIsAlwaysVisible && (!InMeshDesc.bAllowAlwaysVisible || NumLODs > 1))
	{
		bIsAlwaysVisible = false;
	}

	// Use fast path that does not update static draw lists.
	bStaticElementsAlwaysUseProxyPrimitiveUniformBuffer = true;

	// Nanite always uses GPUScene, so we can skip expensive primitive uniform buffer updates.
	bVFRequiresPrimitiveUniformBuffer = false;

	PixelProgrammableDistance = InMeshDesc.NanitePixelProgrammableDistance;

	bCompatibleWithLumenCardSharing = MaterialAudit.bCompatibleWithLumenCardSharing;

	// Get the pre-skinned local bounds
	InMeshDesc.GetPreSkinnedLocalBounds(PreSkinnedLocalBounds);

	if (InMeshDesc.bPerBoneMotionBlur)
	{
		bAlwaysHasVelocity = true;
	}

	const uint32 FirstLODIndex = 0; // Only data from LOD0 is used.
	const FSkeletalMeshLODRenderData& MeshResources = RenderData->LODRenderData[FirstLODIndex];
	const FSkeletalMeshLODInfo& MeshInfo = *(SkinnedAsset->GetLODInfo(FirstLODIndex));

	const TArray<FSkelMeshRenderSection>& MeshSections = MeshResources.RenderSections;
	uint32 SectionNumTwoSidedTriangles = 0;
	uint32 SectionNumTriangles = 0;

	const int32 NumMeshSections = MeshSections.Num();
	if (NumMeshSections == 0)
	{	
		UE_LOGF(LogSkinnedAsset, Error,
			"Nanite skeletal mesh has no mesh sections in LOD0. Rendering will fail for this scene proxy (%ls).",
			*SkinnedAsset->GetPathName());
	}

	MaterialSections.SetNum(NumMeshSections);

	// Material indices of sections with Nanite cloth. Raster bins are per material index, so sections sharing a material share it.
	TArray<TPair<int32, int32>, TInlineAllocator<8>> ClothMaterialAssets;	// Material index, clothing asset index
	TArray<int32, TInlineAllocator<4>> ClothAssetsWithoutUsage;
	TArray<int32, TInlineAllocator<4>> ClothMaterialIndicesWithoutUsage;

	for (int32 SectionIndex = 0; SectionIndex < NumMeshSections; ++SectionIndex)
	{
		const FSkelMeshRenderSection& MeshSection = MeshSections[SectionIndex];
		FMaterialSection& MaterialSection = MaterialSections[SectionIndex];
		MaterialSection.MaterialIndex = MeshSection.MaterialIndex;
		MaterialSection.bCastShadow = MeshSection.bCastShadow;

		// If we are at a dropped LOD, route material index through the LODMaterialMap in the LODInfo struct.
		//
		// The index used to fetch the shading material is kept in a local variable instead of updating 
		// MaterialSection.MaterialIndex, because MaterialSection.MaterialIndex needs to match the original 
		// material index baked into the cluster triangles.
		int32 UseMaterialIndex = MaterialSection.MaterialIndex;
		{
			if (SectionIndex < MeshInfo.LODMaterialMap.Num() && SkinnedAsset->IsValidMaterialIndex(MeshInfo.LODMaterialMap[SectionIndex]))
			{
				UseMaterialIndex = MeshInfo.LODMaterialMap[SectionIndex];
				UseMaterialIndex = FMath::Clamp(UseMaterialIndex, 0, SkinnedAsset->GetNumMaterials());
			}
		}

		// Keep track of highest observed material index.
		MaterialMaxIndex = FMath::Max(MaterialSection.MaterialIndex, MaterialMaxIndex);

		MaterialSection.bHasVoxels = NaniteVoxelsSupported() && (Resources->VoxelMaterialsMask & (1ull << MaterialSection.MaterialIndex)) != 0;
		MaterialSection.bHasCurves = NaniteCurvesSupported() && Resources->NumInputCurves > 0;
		bool bHasAssemblies = NaniteAssembliesSupported() && Resources->NumAssemblyTransforms > 0;

		// If Section is hidden, do not cast shadow
		MaterialSection.bHidden = MeshObject->IsMaterialHidden(FirstLODIndex, UseMaterialIndex) || MeshSection.bDisabled;

	#if WITH_EDITORONLY_DATA
		MaterialSection.bSelected = false;
		if (GIsEditor)
		{
			if (InMeshDesc.GetSelectedEditorMaterial() != INDEX_NONE)
			{
				MaterialSection.bSelected = (InMeshDesc.GetSelectedEditorMaterial() == UseMaterialIndex);
			}
			else if (InMeshDesc.GetSelectedEditorSection() != INDEX_NONE)
			{
				MaterialSection.bSelected = (InMeshDesc.GetSelectedEditorSection() == SectionIndex);
			}

			if ((InMeshDesc.GetMaterialPreview() != INDEX_NONE) && (InMeshDesc.GetMaterialPreview() != UseMaterialIndex))
			{
				MaterialSection.bHidden = true;
			}
			if ((InMeshDesc.GetSectionPreview() != INDEX_NONE) && (InMeshDesc.GetSectionPreview() != SectionIndex))
			{
				MaterialSection.bHidden = true;
			}
		}
	#endif

		// If the material is NULL, or isn't flagged for use with skeletal meshes, it will be replaced by the default material or hidden.
		IMaterial* ShadingMaterial = !MaterialSection.bHidden ? InMeshDesc.GetMaterial(UseMaterialIndex) : nullptr;
		//check(ShadingMaterial);
		/*if (bForceDefaultMaterial || (GForceDefaultMaterial && Material && !IsTranslucentBlendMode(*Material)))
		{
			Material = UMaterial::GetDefaultMaterial(MD_Surface);
			MaterialRelevance |= Material->GetRelevance(FeatureLevel);
		}*/

		// Usage flags are asset state; a null asset (no material, or one that has not resolved) falls back below.
		UMaterialInterface* ShadingAsset = ShadingMaterial ? ShadingMaterial->GetSourceAsset() : nullptr;

		bool bValidUsage = ShadingAsset && ShadingAsset->CheckMaterialUsage_Concurrent(MATUSAGE_SkeletalMesh) && ShadingAsset->CheckMaterialUsage_Concurrent(MATUSAGE_Nanite);

		if (MaterialSection.bHasVoxels && ShadingAsset && !ShadingAsset->CheckMaterialUsage_Concurrent(MATUSAGE_Voxels))
		{
			bValidUsage = false;
		}

		if (MaterialSection.bHasCurves && ShadingAsset && !ShadingAsset->CheckMaterialUsage_Concurrent(MATUSAGE_Curves))
		{
			bValidUsage = false;
		}

		if (bHasAssemblies && ShadingAsset && !ShadingAsset->CheckMaterialUsage_Concurrent(MATUSAGE_NaniteAssemblies))
		{
			bValidUsage = false;
		}

		if (ShadingAsset == nullptr || !bValidUsage || InMeshDesc.UsePSOPrecacheFallbackMaterial())
		{
			UMaterialInterface* FallbackMaterial = (InMeshDesc.UsePSOPrecacheFallbackMaterial() && UPSOPrecacheSettingsManager::GetFallbackMaterial()) ? UPSOPrecacheSettingsManager::GetFallbackMaterial() : UMaterial::GetDefaultMaterial(MD_Surface);
			ShadingMaterial = MaterialSection.bHidden ? GEngine->NaniteHiddenSectionMaterial.Get() : FallbackMaterial;
			ShadingAsset = ShadingMaterial->GetSourceAsset();
		}

		MaterialSection.ShadingMaterialProxy = ShadingMaterial->GetRenderProxy();

		// Nanite cloth needs the clothing usage, like non-Nanite cloth: its shaders are only compiled for materials used with clothing.
		// Without it the section can't render cloth, and neither does the rest of its clothing asset: culling, velocity and tangents
		// evaluate cloth per clothing asset, not per section. Hidden sections don't render: they take no part in this.
		if (NaniteSkinnedMeshesSupported() &&
			!MaterialSection.bHidden &&
			MeshSection.HasClothingData() &&
			MeshObject->HasNaniteCloth(MeshSection.CorrespondClothAssetIndex))
		{
			// Special engine materials pass every usage check, but of those only the default material compiles the cloth shaders
			const bool bUsage = ShadingAsset->CheckMaterialUsage_Concurrent(MATUSAGE_Clothing);
			const UMaterial* BaseMaterial = ShadingAsset->GetMaterial_Concurrent();
			const bool bCompilesCloth = BaseMaterial && (BaseMaterial->IsDefaultMaterial() || BaseMaterial->GetUsageByFlag(MATUSAGE_Clothing));

			if (bUsage && bCompilesCloth)
			{
				ClothMaterialAssets.Emplace(MaterialSection.MaterialIndex, MeshSection.CorrespondClothAssetIndex);
			}
			else
			{
				ClothAssetsWithoutUsage.AddUnique(MeshSection.CorrespondClothAssetIndex);
				ClothMaterialIndicesWithoutUsage.AddUnique(MaterialSection.MaterialIndex);
			}
		}

		MaterialSection.LocalUVDensities = MaterialAudit.GetLocalUVDensities(UseMaterialIndex);

		SectionNumTwoSidedTriangles += ShadingAsset->IsTwoSided() ? MeshSection.NumTriangles : 0;
		SectionNumTriangles += MeshSection.NumTriangles;

		//MaterialsInUse_GameThread.Add(ShadingMaterial);
	}

	const bool bMostlyTwoSided = SectionNumTwoSidedTriangles * 4 >= SectionNumTriangles;

	// Sections with the same material index share a raster bin: none of them can render cloth if one can't
	for (const TPair<int32, int32>& MaterialAsset : ClothMaterialAssets)
	{
		if (ClothMaterialIndicesWithoutUsage.Contains(MaterialAsset.Key))
		{
			ClothAssetsWithoutUsage.AddUnique(MaterialAsset.Value);
		}
	}

	for (const int32 ClothAssetIndex : ClothAssetsWithoutUsage)
	{
		UE_LOGF(LogSkeletalMesh, Warning, "Nanite cloth: %ls has a section bound to clothing asset %d whose material isn't used with clothing: the clothing asset renders skinned.",
			*InMeshDesc.GetSkinnedAsset()->GetName(), ClothAssetIndex);
		MeshObject->DisableNaniteCloth(ClothAssetIndex);
	}

	TSet<int32> ClothMaterialIndices;
	for (const TPair<int32, int32>& MaterialAsset : ClothMaterialAssets)
	{
		if (!ClothAssetsWithoutUsage.Contains(MaterialAsset.Value) && !ClothMaterialIndicesWithoutUsage.Contains(MaterialAsset.Key))
		{
			ClothMaterialIndices.Add(MaterialAsset.Key);
		}
	}

	for (FMaterialSection& MaterialSection : MaterialSections)
	{
		MaterialSection.bCloth = ClothMaterialIndices.Contains(MaterialSection.MaterialIndex);
	}

	// Now that the material sections are initialized, we can make material-dependent calculations
	OnMaterialsUpdated();

	// Nanite supports distance field representation for fully opaque meshes.
	bSupportsDistanceFieldRepresentation = false;// CombinedMaterialRelevance.bOpaque&& DistanceFieldData&& DistanceFieldData->IsValid();;

#if RHI_RAYTRACING
	//bHasRayTracingInstances = false;
#endif

	FilterFlags = EFilterFlags::SkeletalMesh;
	FilterFlags |= InMeshDesc.Mobility == EComponentMobility::Static ? EFilterFlags::StaticMobility : EFilterFlags::NonStaticMobility;

	bReverseCulling = false;// InComponent->bReverseCulling;

#if RHI_RAYTRACING
	bHasRayTracingRepresentation = IsRayTracingAllowed() && SkinnedAsset->GetSupportRayTracing();

	if (bHasRayTracingRepresentation)
	{
		const int32 LODCount = RenderData->LODRenderData.Num();
		RayTracingFallbackLODs.SetNum(LODCount);

		for (int32 LODIndex = 0; LODIndex < LODCount; ++LODIndex)
		{
			const FSkeletalMeshLODRenderData& LODRenderData = RenderData->LODRenderData[LODIndex];
			const FSkeletalMeshLODInfo* LODInfo = SkinnedAsset->GetLODInfo(LODIndex);

			FSkinnedFallbackLODInfo& FallbackLOD = RayTracingFallbackLODs[LODIndex];
			FallbackLOD.Sections.SetNum(LODRenderData.RenderSections.Num());

			for (int32 SectionIndex = 0; SectionIndex < LODRenderData.RenderSections.Num(); ++SectionIndex)
			{
				const FSkelMeshRenderSection& RenderSection = LODRenderData.RenderSections[SectionIndex];

				// If we are at a dropped LOD, route material index through the LODMaterialMap in the LODInfo struct.
				int32 UseMaterialIndex = RenderSection.MaterialIndex;
				if (LODInfo && SectionIndex < LODInfo->LODMaterialMap.Num() && SkinnedAsset->IsValidMaterialIndex(LODInfo->LODMaterialMap[SectionIndex]))
				{
					UseMaterialIndex = FMath::Clamp(LODInfo->LODMaterialMap[SectionIndex], 0, SkinnedAsset->GetNumMaterials());
				}

				IMaterial* ShadingMaterial = InMeshDesc.GetMaterial(UseMaterialIndex);
				// Sections are built with a resolved asset; substitute otherwise.
				if (ShadingMaterial == nullptr || ShadingMaterial->GetSourceAsset() == nullptr)
				{
					ShadingMaterial = UMaterial::GetDefaultMaterial(MD_Surface);
				}

				FallbackLOD.Sections[SectionIndex].MaterialProxy = ShadingMaterial->GetRenderProxy();
				FallbackLOD.Sections[SectionIndex].MaterialIndex = UseMaterialIndex;
			}
		}
	}

	bAllowNaniteRayTracing = GNaniteRayTracingSkinnedMeshes;

	if (!UsesNaniteRayTracing(*this))
	{
		bUseRayTracingCache = bHasRayTracingRepresentation && MeshObject->SkinningSceneExtensionPrivateData.IsSkinningCacheEligible(ESkinningCacheEligibility::RayTracing);
		bDynamicRayTracingGeometry |= bUseRayTracingCache;
	}
	else
	{
		bUseRayTracingCache = false;
		bDynamicRayTracingGeometry = false;
	}
#endif

	bOpaqueOrMasked = true; // Nanite only supports opaque
	UpdateVisibleInLumenScene();
	UpdateLumenCardsFromBounds(bMostlyTwoSided);
}

FSkinnedSceneProxy::~FSkinnedSceneProxy()
{
}

void FSkinnedSceneProxy::CreateRenderThreadResources(FRHICommandListBase& RHICmdList)
{
	check(Resources->RuntimeResourceID != INDEX_NONE && Resources->HierarchyOffset != INDEX_NONE);
	SceneExtensionProxy->CreateRenderThreadResources(GetScene(), RHICmdList);

	FSkinnedSceneProxyDelegates::OnCreateRenderThreadResources.Broadcast(this);
}

void FSkinnedSceneProxy::DestroyRenderThreadResources()
{
	SceneExtensionProxy->DestroyRenderThreadResources();
	FSkinnedSceneProxyDelegates::OnDestroyRenderThreadResources.Broadcast(this);
}

SIZE_T FSkinnedSceneProxy::GetTypeHash() const
{
	static size_t UniquePointer;
	return reinterpret_cast<size_t>(&UniquePointer);
}

FPrimitiveViewRelevance	FSkinnedSceneProxy::GetViewRelevance(const FSceneView* View) const
{
	LLM_SCOPE_BYTAG(Nanite);

	FPrimitiveViewRelevance Result;
	Result.bDrawRelevance = IsShown(View) && !!View->Family->EngineShowFlags.As<FPrimitiveShowFlags>().NaniteMeshes;
	Result.bShadowRelevance = IsShadowCast(View);
	Result.bRenderCustomDepth = Nanite::GetSupportsCustomDepthRendering() && ShouldRenderCustomDepth();
	Result.bUsesLightingChannels = GetLightingChannelMask() != GetDefaultLightingChannelMask();

	// Always render the Nanite mesh data with static relevance.
	Result.bStaticRelevance = true;

	// Should always be covered by constructor of Nanite scene proxy.
	Result.bRenderInMainPass = true;

#if WITH_EDITOR
	// Needed for selection outlines
	Result.bEditorVisualizeLevelInstanceRelevance = IsEditingLevelInstanceChild();
	Result.bEditorStaticSelectionRelevance = (WantsEditorEffects() || IsSelected() || IsHovered());
#endif

	const auto& EngineShowFlags = View->Family->EngineShowFlags;

	const auto IsDynamic = [&]
	{
	#if !(UE_BUILD_SHIPPING) || WITH_EDITOR
		return IsRichView(*View->Family)
			|| EngineShowFlags.As<FDebugShowFlags>().Bones
			|| EngineShowFlags.As<FDebugShowFlags>().Collision
			|| EngineShowFlags.As<FDebugShowFlags>().Bounds
			|| IsSelected()
		#if WITH_EDITORONLY_DATA
			|| MeshObject->SelectedEditorMaterial != INDEX_NONE
			|| MeshObject->SelectedEditorSection != INDEX_NONE
		#endif
			|| GetGPUSkinCacheVisualizationData().IsActive();
	#else
		return false;
	#endif
	};

	Result.bDynamicRelevance = IsDynamic();

	CombinedMaterialRelevance.SetPrimitiveViewRelevance(Result);
	Result.bVelocityRelevance = DrawsVelocity();

	if (NumLODs > 1)
	{
		// View relevance is updated once per frame per view across all views in the frame (including shadows) so we update the LOD level for next frame here.
		MeshObject->UpdateMinDesiredLODLevel(View, GetBounds());
	}

	return Result;
}

#if WITH_EDITOR

HHitProxy* FSkinnedSceneProxy::CreateHitProxies(UPrimitiveComponent* Component, TArray<TRefCountPtr<HHitProxy>>& OutHitProxies)
{
	LLM_SCOPE_BYTAG(Nanite);

	switch (HitProxyMode)
	{
	case FSceneProxyBase::EHitProxyMode::MaterialSection:
	{
		if (Component->GetOwner())
		{
			// Generate separate hit proxies for each material section, so that we can perform hit tests against each one.
			for (int32 SectionIndex = 0; SectionIndex < MaterialSections.Num(); ++SectionIndex)
			{
				FMaterialSection& Section = MaterialSections[SectionIndex];

				HHitProxy* ActorHitProxy = nullptr;
				if (Component->GetOwner())
				{
					ActorHitProxy = new HActor(Component->GetOwner(), Component, Component->HitProxyPriority, SectionIndex, SectionIndex);
				}

				if (ActorHitProxy)
				{
					check(Section.HitProxyId == FHitProxyId());
					Section.HitProxyId = ActorHitProxy->Id;
					OutHitProxies.Add(ActorHitProxy);
				}
			}
		}
		break;
	}

	default:
		break;
	}

	return Super::CreateHitProxies(Component, OutHitProxies);
}

#endif

void FSkinnedSceneProxy::DrawStaticElements(FStaticPrimitiveDrawInterface* PDI)
{
	const FLightCacheInterface* LCI = nullptr;
	DrawStaticElementsInternal(PDI, LCI);
}

void FSkinnedSceneProxy::GetDynamicMeshElements(const TArray<const FSceneView*>& Views, const FSceneViewFamily& ViewFamily, uint32 VisibilityMap, FMeshElementCollector& Collector) const
{
#if !(UE_BUILD_SHIPPING || UE_BUILD_TEST)
	if (!MeshObject)
	{
		return;
	}

	TRACE_CPUPROFILER_EVENT_SCOPE(SkeletalMesh);

	const FEngineShowFlags& EngineShowFlags = ViewFamily.EngineShowFlags;

	for (int32 ViewIndex = 0; ViewIndex < Views.Num(); ViewIndex++)
	{
		if (VisibilityMap & (1 << ViewIndex))
		{
#if UE_ENABLE_DEBUG_DRAWING
			if (EngineShowFlags.As<FDebugShowFlags>().MassProperties && DebugMassData.Num() > 0)
			{
				FPrimitiveDrawInterface* PDI = Collector.GetPDI(ViewIndex);
				if (MeshObject->GetComponentSpaceTransforms())
				{
					const TArray<FTransform>& ComponentSpaceTransforms = *MeshObject->GetComponentSpaceTransforms();

					for (const FDebugMassData& DebugMass : DebugMassData)
					{
						if (ComponentSpaceTransforms.IsValidIndex(DebugMass.BoneIndex))
						{
							const FTransform BoneToWorld = ComponentSpaceTransforms[DebugMass.BoneIndex] * FTransform(GetLocalToWorld());
							DebugMass.DrawDebugMass(PDI, BoneToWorld);
						}
					}
				}
			}
#endif

			if (ViewFamily.EngineShowFlags.As<FPrimitiveShowFlags>().SkeletalMeshes)
			{
				RenderBounds(Collector.GetPDI(ViewIndex), ViewFamily.EngineShowFlags, GetBounds(), IsSelected());
			}

			if (ViewFamily.EngineShowFlags.As<FDebugShowFlags>().Bones || bDrawDebugSkeleton)
			{
				DebugDrawSkeleton(ViewIndex, Collector, ViewFamily.EngineShowFlags);
			}
		}
	}
#endif
}

void FSkinnedSceneProxy::GetPreSkinnedLocalBounds(FBoxSphereBounds& OutBounds) const
{
	OutBounds = PreSkinnedLocalBounds;
}

void FSkinnedSceneProxy::DebugDrawSkeleton(int32 ViewIndex, FMeshElementCollector& Collector, const FEngineShowFlags& EngineShowFlags) const
{
#if !(UE_BUILD_SHIPPING || UE_BUILD_TEST)
	if (!MeshObject->GetComponentSpaceTransforms())
	{
		return;
	}

	FMatrix ProxyLocalToWorld = GetLocalToWorld();

	if (ProxyLocalToWorld.GetScaledAxis(EAxis::X).IsNearlyZero(UE_SMALL_NUMBER) &&
		ProxyLocalToWorld.GetScaledAxis(EAxis::Y).IsNearlyZero(UE_SMALL_NUMBER) &&
		ProxyLocalToWorld.GetScaledAxis(EAxis::Z).IsNearlyZero(UE_SMALL_NUMBER))
	{
		// Cannot draw this, world matrix not valid
		return;
	}

	FMatrix WorldToLocal = GetLocalToWorld().InverseFast();
	FTransform LocalToWorldTransform(ProxyLocalToWorld);

	auto MakeRandomColorForSkeleton = [](uint32 InUID)
	{
		FRandomStream Stream((int32)InUID);
		const uint8 Hue = (uint8)(Stream.FRand() * 255.f);
		return FLinearColor::MakeFromHSV8(Hue, 255, 255);
	};

	FPrimitiveDrawInterface* PDI = Collector.GetPDI(ViewIndex);
	TArray<FTransform>& ComponentSpaceTransforms = *MeshObject->GetComponentSpaceTransforms();

	for (int32 Index = 0; Index < ComponentSpaceTransforms.Num(); ++Index)
	{
		const int32 ParentIndex = SkinnedAsset->GetRefSkeleton().GetParentIndex(Index);
		FVector Start, End;

		FLinearColor LineColor = DebugDrawColor.Get(MakeRandomColorForSkeleton(GetPrimitiveComponentId().PrimIDValue));
		const FTransform Transform = ComponentSpaceTransforms[Index] * LocalToWorldTransform;

		if (ParentIndex >= 0)
		{
			Start = (ComponentSpaceTransforms[ParentIndex] * LocalToWorldTransform).GetLocation();
			End = Transform.GetLocation();
		}
		else
		{
			Start = LocalToWorldTransform.GetLocation();
			End = Transform.GetLocation();
		}

		if (EngineShowFlags.As<FDebugShowFlags>().Bones || bDrawDebugSkeleton)
		{
			if (CVarDebugDrawSimpleBones.GetValueOnRenderThread() != 0)
			{
				PDI->DrawLine(Start, End, LineColor, SDPG_Foreground, 0.0f, 1.0f);
			}
			else
			{
				SkeletalDebugRendering::DrawWireBone(PDI, Start, End, LineColor, SDPG_Foreground);
			}

			if (CVarDebugDrawBoneAxes.GetValueOnRenderThread() != 0)
			{
				SkeletalDebugRendering::DrawAxes(PDI, Transform, SDPG_Foreground);
			}
		}
	}
#endif
}

#if RHI_RAYTRACING

int32 FSkinnedSceneProxy::GetFirstValidStaticRayTracingGeometryLODIndex() const
{
	// TODO: Should use r.RayTracing.Geometry.SkeletalMeshes.LODBias here instead?
	const int32 RayTracingLODBias = CVarRayTracingNaniteProxyMeshesLODBias.GetValueOnRenderThread();

	int32 RayTracingMinLOD = RenderData->CurrentFirstLODIdx;
	RayTracingMinLOD = FMath::Clamp(RayTracingMinLOD + RayTracingLODBias, RayTracingMinLOD, NumLODs - 1);

	// find the first valid RT geometry index
	for (int32 LODIndex = RayTracingMinLOD; LODIndex < NumLODs; ++LODIndex)
	{
		const FSkeletalMeshLODRenderData& LODData = RenderData->LODRenderData[LODIndex];
		const FRayTracingGeometry& RayTracingGeometry = LODData.StaticRayTracingGeometry;

		if (RayTracingGeometry.IsValid() && !RayTracingGeometry.IsEvicted() && !RayTracingGeometry.HasPendingBuildRequest())
		{
			return LODIndex;
		}
	}

	return INDEX_NONE;
}

void FSkinnedSceneProxy::SetupFallbackRayTracingMaterials(int32 LODIndex, bool bUseStaticRayTracingGeometry, bool bWillCacheInstance, TArray<FMeshBatch>& OutMaterials) const
{
	check(RenderData->LODRenderData.IsValidIndex(LODIndex));
	check(RayTracingFallbackLODs.IsValidIndex(LODIndex));
	const FSkeletalMeshLODRenderData& LODData = RenderData->LODRenderData[LODIndex];
	const FSkinnedFallbackLODInfo& FallbackLOD = RayTracingFallbackLODs[LODIndex];
	check(FallbackLOD.Sections.Num() == LODData.RenderSections.Num());

	OutMaterials.SetNum(LODData.RenderSections.Num());

	for (int32 SectionIndex = 0; SectionIndex < OutMaterials.Num(); ++SectionIndex)
	{
		const bool bWireframe = false;

		const FSkelMeshRenderSection& RenderSection = LODData.RenderSections[SectionIndex];
		const FSkinnedFallbackLODInfo::FSectionInfo& SectionInfo = FallbackLOD.Sections[SectionIndex];

		FMeshBatch& MeshBatch = OutMaterials[SectionIndex];
		MeshBatch.Type = PT_TriangleList;
		MeshBatch.VertexFactory = bUseStaticRayTracingGeometry
			? MeshObject->GetStaticSkinVertexFactory(LODIndex, SectionIndex, ESkinVertexFactoryMode::RayTracing)
			: MeshObject->GetSkinVertexFactory(nullptr, LODIndex, SectionIndex, ESkinVertexFactoryMode::RayTracing);
		check(MeshBatch.VertexFactory != nullptr);

		MeshBatch.MaterialRenderProxy = SectionInfo.MaterialProxy;
		MeshBatch.bWireframe = bWireframe;
		MeshBatch.SegmentIndex = SectionIndex;
		MeshBatch.LODIndex = bWillCacheInstance ? 0 : LODIndex; // CacheRayTracingPrimitive(...) currently assumes that primitives with CacheInstances flag only cache mesh commands for one LOD
		MeshBatch.CastRayTracedShadow = RenderSection.bCastShadow && CastsDynamicShadow(); // Relying on BuildInstanceMaskAndFlags(...) to check Material.CastsRayTracedShadows()
		MeshBatch.bForceTwoSidedInRayTracing = (Resources->VoxelMaterialsMask & (1ull << RenderSection.MaterialIndex)) != 0;

		FMeshBatchElement& MeshBatchElement = MeshBatch.Elements[0];
		MeshBatchElement.IndexBuffer = LODData.MultiSizeIndexContainer.GetIndexBuffer();
		MeshBatchElement.FirstIndex = RenderSection.BaseIndex;
		MeshBatchElement.MinVertexIndex = RenderSection.GetVertexBufferIndex();
		MeshBatchElement.MaxVertexIndex = RenderSection.GetVertexBufferIndex() + RenderSection.GetNumVertices() - 1;
		MeshBatchElement.NumPrimitives = RenderSection.NumTriangles;
		MeshBatchElement.PrimitiveUniformBuffer = GetUniformBuffer();
	}
}

void FSkinnedSceneProxy::GetDynamicRayTracingInstances(FRayTracingInstanceCollector& Collector)
{
	if (!CVarRayTracingNaniteSkinnedProxyMeshes.GetValueOnRenderThread())
	{
		return;
	}

	if (bUseRayTracingCache)
	{
		UE::SkinningCache::GatherRayTracingInstances(Collector, GetScene(), *MeshObject, *RenderData, [this](int32 LODIndex, TArray<FMeshBatch>& OutMeshBatches)
		{
			const bool bUseStaticRayTracingGeometry = false;
			const bool bWillCacheInstance = false;
			SetupFallbackRayTracingMaterials(LODIndex, bUseStaticRayTracingGeometry, bWillCacheInstance, OutMeshBatches);

			const TArray<FSkelMeshRenderSection>& Sections = RenderData->LODRenderData[LODIndex].RenderSections;

			OutMeshBatches.RemoveAll([this, LODIndex, &Sections](const FMeshBatch& MeshBatch)
			{
				const int32 SectionIndex = MeshBatch.SegmentIndex;
				return Sections[SectionIndex].bDisabled || MeshObject->IsSectionHidden(LODIndex, SectionIndex);
			});
		});
		return;
	}

	if (MeshObject->GetRayTracingLOD() < RenderData->CurrentFirstLODIdx)
	{
		return;
	}

	TConstArrayView<const FSceneView*> Views = Collector.GetViews();
	const uint32 VisibilityMap = Collector.GetVisibilityMap();

	// RT geometry will be generated based on first active view and then reused for all other views
	// TODO: Expose a way for developers to control whether to reuse RT geometry or create one per-view
	const int32 FirstActiveViewIndex = FMath::CountTrailingZeros(VisibilityMap);
	checkf(Views.IsValidIndex(FirstActiveViewIndex), TEXT("There should be at least one active view when calling GetDynamicRayTracingInstances(...)."));

	// Check if there's a dynamic ray tracing geometry and update it if necessary

	FRayTracingGeometry* RayTracingGeometryToUpdate = MeshObject->GetRayTracingGeometry();

	if (RayTracingGeometryToUpdate)
	{
		// Update BLAS if build is required, RT geometry is not valid or evicted
		bool bRequiresUpdate = RayTracingGeometryToUpdate->GetRequiresUpdate() || !RayTracingGeometryToUpdate->IsValid() || RayTracingGeometryToUpdate->IsEvicted();

		// TODO: Support WPO

		if (bRequiresUpdate)
		{
			// No compute shader update required - just a BLAS build/update
			FRayTracingDynamicGeometryUpdateParams UpdateParams;
			UpdateParams.Geometry = RayTracingGeometryToUpdate;

			Collector.AddRayTracingGeometryUpdate(FirstActiveViewIndex, MoveTemp(UpdateParams));
		}
	}

	// Otherwise try to fallback to the static ray tracing geometry

	const bool bUseStaticRayTracingGeometry = RayTracingGeometryToUpdate == nullptr;

	const FRayTracingGeometry* RayTracingGeometry = bUseStaticRayTracingGeometry ? MeshObject->GetStaticRayTracingGeometry() : RayTracingGeometryToUpdate;

	if (RayTracingGeometry == nullptr)
	{
		return;
	}

	// Setup materials for each segment
	const int32 LODIndex = MeshObject->GetRayTracingLOD();
	check(LODIndex < RenderData->LODRenderData.Num());
	const FSkeletalMeshLODRenderData& LODData = RenderData->LODRenderData[LODIndex];

	check(LODData.RenderSections.Num() > 0);
	check(LODData.RenderSections.Num() == RayTracingGeometry->GetInitializer().Segments.Num());

	FRayTracingInstance RayTracingInstance;
	RayTracingInstance.Geometry = RayTracingGeometry;
	// Instance transforms are copied from GPUScene while building ray tracing instance buffer.
	RayTracingInstance.NumTransforms = GetNumInstanceSceneDataEntries(GetScene(), GetPrimitiveSceneInfo());

	// Setup the cached materials again when the LOD changes
	if (LODIndex != CachedRayTracingMaterialsLODIndex)
	{
		CachedRayTracingMaterials.Reset();
		SetupFallbackRayTracingMaterials(LODIndex, bUseStaticRayTracingGeometry, /*bWillCacheInstance*/ false, CachedRayTracingMaterials);
		CachedRayTracingMaterialsLODIndex = LODIndex;
	}
	else
	{
		check(RenderData->LODRenderData[LODIndex].RenderSections.Num() == CachedRayTracingMaterials.Num());
	}

	RayTracingInstance.MaterialsView = CachedRayTracingMaterials;

	for (int32 ViewIndex = 0; ViewIndex < Views.Num(); ViewIndex++)
	{
		if ((VisibilityMap & (1 << ViewIndex)) == 0)
		{
			continue;
		}

		Collector.AddRayTracingInstance(ViewIndex, RayTracingInstance);
	}
}

ERayTracingPrimitiveFlags FSkinnedSceneProxy::GetRayTracingPrimitiveFlags()
{
	if (CVarRayTracingNaniteSkinnedProxyMeshes.GetValueOnRenderThread() == 0 || CVarRayTracingNaniteProxyMeshes.GetValueOnRenderThread() == 0)
	{
		return ERayTracingPrimitiveFlags::Exclude;
	}

	if (bDynamicRayTracingGeometry)
	{
		// Skip Nanite implementation and use base implementation instead
		return Super::GetRayTracingPrimitiveFlags();
	}

	if (!HasRayTracingRepresentation())
	{
		return ERayTracingPrimitiveFlags::Exclude;
	}

	if (!(IsVisibleInRayTracing() && ShouldRenderInMainPass() && (IsDrawnInGame() || AffectsIndirectLightingWhileHidden() || CastsHiddenShadow())) && !IsRayTracingFarField())
	{
		return ERayTracingPrimitiveFlags::Exclude;
	}

	static const auto RayTracingSkeletalMeshesCVar = IConsoleManager::Get().FindTConsoleVariableDataInt(TEXT("r.RayTracing.Geometry.SkeletalMeshes"));

	if (RayTracingSkeletalMeshesCVar && RayTracingSkeletalMeshesCVar->GetValueOnRenderThread() <= 0)
	{
		return ERayTracingPrimitiveFlags::Exclude;
	}

	if (IsFirstPerson())
	{
		// First person primitives are currently not supported in raytracing as this kind of geometry only makes sense from the camera's point of view.
		return ERayTracingPrimitiveFlags::Exclude;
	}

	const bool bUsingNaniteRayTracing = UsesNaniteRayTracing(*this);
	const bool bIsRayTracingFarField = IsRayTracingFarField();

	int32 LODIndex = INDEX_NONE;

	if (bUsingNaniteRayTracing)
	{
		LODIndex = 0;
	}
	else
	{
		// try and find the first valid RT geometry index
		LODIndex = GetFirstValidStaticRayTracingGeometryLODIndex();

		if (LODIndex == INDEX_NONE)
		{
			// Use Skip rather than Exclude so the primitive drives reference based residency.
			ERayTracingPrimitiveFlags ResultFlags = ERayTracingPrimitiveFlags::Skip;

			if (bIsRayTracingFarField)
			{
				ResultFlags |= ERayTracingPrimitiveFlags::FarField;
			}

			return ResultFlags;
		}
	}

	// setup the flags
	ERayTracingPrimitiveFlags ResultFlags = ERayTracingPrimitiveFlags::CacheInstances;

	if (bIsRayTracingFarField)
	{
		ResultFlags |= ERayTracingPrimitiveFlags::FarField;
	}

	return ResultFlags;
}

void FSkinnedSceneProxy::GetStaticRayTracingInstances(FStaticRayTracingInstances& OutRayTracingInstances)
{
	if (bDynamicRayTracingGeometry)
	{
		// Skip Nanite implementation and use base implementation instead
		Super::GetStaticRayTracingInstances(OutRayTracingInstances);
		return;
	}

	const bool bUsingNaniteRayTracing = UsesNaniteRayTracing(*this);

	int32 LODIndex = INDEX_NONE;
	const FRayTracingGeometry* StaticRayTracingGeometry = nullptr;
	TArray<FMeshBatch> RayTracingMaterials;

	// TODO: check if fallback materials should when !bUsingNaniteRayTracing
	if (bUsingNaniteRayTracing)
	{
		LODIndex = 0;
		StaticRayTracingGeometry = nullptr;
		SetupRayTracingMaterials(RayTracingMaterials);
	}
	else
	{
		// try and find the first valid RT geometry index
		LODIndex = GetFirstValidStaticRayTracingGeometryLODIndex();

		if (LODIndex == INDEX_NONE)
		{
			return;
		}

		StaticRayTracingGeometry = &RenderData->LODRenderData[LODIndex].StaticRayTracingGeometry;

		SetupFallbackRayTracingMaterials(LODIndex, /*bUseStaticRayTracingGeometry*/ true, /*bWillCacheInstance*/ true, RayTracingMaterials);

		const TArray<FSkelMeshRenderSection>& Sections = RenderData->LODRenderData[LODIndex].RenderSections;

		// The static geometry LOD indexes render data, which can have more LODs than the mesh object; IsSectionHidden handles that.
		RayTracingMaterials.RemoveAll([this, LODIndex, &Sections](const FMeshBatch& MeshBatch)
		{
			const int32 SectionIndex = MeshBatch.SegmentIndex;
			return Sections[SectionIndex].bDisabled || MeshObject->IsSectionHidden(LODIndex, SectionIndex);
		});
	}

	FStaticRayTracingInstancesLOD& StaticRayTracingInstancesLOD = OutRayTracingInstances.LODs.AddDefaulted_GetRef();

	if (RayTracingMaterials.IsEmpty())
	{
		return; // don't output an instance if it has no materials
	}

	FRayTracingInstance& RayTracingInstance = StaticRayTracingInstancesLOD.Instances.AddDefaulted_GetRef();
	RayTracingInstance.Geometry = StaticRayTracingGeometry;
	RayTracingInstance.Materials = MoveTemp(RayTracingMaterials);
	RayTracingInstance.NumTransforms = GetNumInstanceSceneDataEntries(GetScene(), GetPrimitiveSceneInfo());
}

RayTracing::FGeometryGroupHandle FSkinnedSceneProxy::GetRayTracingGeometryGroupHandle() const
{
	check(IsInRenderingThread() || IsInParallelRenderingThread());
	return RenderData->RayTracingGeometryGroupHandle;
}

TArray<FRayTracingGeometry*> FSkinnedSceneProxy::GetStaticRayTracingGeometries() const
{
	// TODO: implement support for bRenderStatic
	return {};
}

#endif // RHI_RAYTRACING

uint32 FSkinnedSceneProxy::GetMemoryFootprint() const
{
	return sizeof(*this) + GetAllocatedSize();
}

FResourceMeshInfo FSkinnedSceneProxy::GetResourceMeshInfo() const
{
	FResourceMeshInfo OutInfo;

	OutInfo.NumClusters = Resources->NumClusters;
	OutInfo.NumNodes = Resources->NumHierarchyNodes;
	OutInfo.NumVertices = Resources->NumInputVertices;
	OutInfo.NumTriangles = Resources->NumInputTriangles;
	OutInfo.NumCurves = Resources->NumInputCurves;
	OutInfo.NumMaterials = MaterialMaxIndex + 1;
	OutInfo.DebugName = SkinnedAsset->GetFName();

	OutInfo.NumResidentClusters = Resources->NumResidentClusters;
	OutInfo.MaxRayTracingCutClusters = Resources->MaxRayTracingCutClusters;
	OutInfo.MaxRayTracingCutClustersPerAssemblyPart = Resources->MaxRayTracingCutClustersPerAssemblyPart;
	OutInfo.AssemblyPartFirstTransforms = Resources->AssemblyPartFirstTransforms;

	OutInfo.NumAssemblyTransforms = Resources->NumAssemblyTransforms;
	OutInfo.bAssembly = Resources->NumAssemblyTransforms > 0;

	{
		const uint32 FirstLODIndex = 0; // Only data from LOD0 is used.
		const FSkeletalMeshLODRenderData& MeshResources = RenderData->LODRenderData[FirstLODIndex];
		TConstArrayView<FSkelMeshRenderSection> MeshSections = MeshResources.RenderSections;

		OutInfo.NumSegments = MeshSections.Num();

		OutInfo.SegmentMapping.Init(INDEX_NONE, MaterialMaxIndex + 1);

		for (int32 SectionIndex = 0; SectionIndex < MeshSections.Num(); ++SectionIndex)
		{
			const FSkelMeshRenderSection& MeshSection = MeshSections[SectionIndex];
			OutInfo.SegmentMapping[MeshSection.MaterialIndex] = SectionIndex;
		}
	}

	return MoveTemp(OutInfo);
}

FResourcePrimitiveInfo FSkinnedSceneProxy::GetResourcePrimitiveInfo() const
{
	return FResourcePrimitiveInfo(*Resources);
}

bool FSkinnedSceneProxy::GetInstanceWorldPositionOffsetDisableDistance(float& OutWPODisableDistance) const
{
	OutWPODisableDistance = static_cast<float>(InstanceWPODisableDistance);
	return InstanceWPODisableDistance != 0;
}

void FSkinnedSceneProxy::SetWorldPositionOffsetDisableDistance_GameThread(int32 NewValue)
{
	const uint32 ClampedNewValue = static_cast<uint32>(FMath::Max(0, NewValue));
	ENQUEUE_RENDER_COMMAND(CmdSetSkinnedNaniteWPODisableDistance)(
		[this, ClampedNewValue](FRHICommandList&)
		{
			const bool bUpdatePrimitiveData = InstanceWPODisableDistance != ClampedNewValue;
			const bool bUpdateDrawCmds = bUpdatePrimitiveData && (InstanceWPODisableDistance == 0 || ClampedNewValue == 0);

			if (bUpdatePrimitiveData)
			{
				InstanceWPODisableDistance = ClampedNewValue;
				GetScene().RequestUniformBufferUpdate(*GetPrimitiveSceneInfo());
				GetScene().RequestGPUSceneUpdate(*GetPrimitiveSceneInfo(), EPrimitiveDirtyState::ChangedOther);
				if (bUpdateDrawCmds)
				{
					GetRendererModule().RequestStaticMeshUpdate(GetPrimitiveSceneInfo());
				}
			}
		});
}

FDesiredLODLevel FSkinnedSceneProxy::GetDesiredLODLevel_RenderThread(const FSceneView* View) const
{
	return FDesiredLODLevel::CreateFixed(NumLODs > 1 ? MeshObject->GetLOD() : 0);
}

uint8 FSkinnedSceneProxy::GetCurrentFirstLODIdx_RenderThread() const
{
	return NumLODs > 1 ? RenderData->CurrentFirstLODIdx : 0;
}

void FSkinnedSceneProxy::UpdateLumenCardsFromBounds(bool bMostlyTwoSided)
{
	if (CardRepresentationData)
	{
		delete CardRepresentationData;
		CardRepresentationData = nullptr;
	}

	if (!bVisibleInLumenScene || !AllowLumenCardGenerationForSkeletalMeshes(GetFeatureLevelShaderPlatform(GetScene().GetFeatureLevel())))
	{
		return;
	}

	CardRepresentationData = new FCardRepresentationData;
	FMeshCardsBuildData& CardData = CardRepresentationData->MeshCardsBuildData;

	CardData.Bounds = PreSkinnedLocalBounds.GetBox();
	// Skeletal meshes usually doesn't match their surface cache very well due to animation.
	// Mark as two-sided so a high sampling bias is used and hits are accepted even if they don't match well
	CardData.bMostlyTwoSided = true;

	MeshCardRepresentation::SetCardsFromBounds(CardData, bMostlyTwoSided ? ELumenCardDilationMode::DilateOneTexel : ELumenCardDilationMode::Disabled);
}

const FCardRepresentationData* FSkinnedSceneProxy::GetMeshCardRepresentation() const
{
	return CardRepresentationData;
}

void AuditMaterials(const USkinnedMeshComponent* Component, FMaterialAudit& Audit, bool bSetMaterialUsage)
{
	FNaniteResourcesHelper::AuditMaterials(Component, Audit, bSetMaterialUsage);
}

void AuditMaterials(const UStaticMeshComponent* Component, FMaterialAudit& Audit, bool bSetMaterialUsage)
{
	FNaniteResourcesHelper::AuditMaterials(Component, Audit, bSetMaterialUsage);
}

void AuditMaterials(const FStaticMeshSceneProxyDesc* ProxyDesc, FMaterialAudit& Audit, bool bSetMaterialUsage)
{
	FNaniteResourcesHelper::AuditMaterials(ProxyDesc, Audit, bSetMaterialUsage);
}

void AuditMaterials(const FSkinnedMeshSceneProxyDesc* ProxyDesc, FMaterialAudit& Audit, bool bSetMaterialUsage)
{
	FNaniteResourcesHelper::AuditMaterials(ProxyDesc, Audit, bSetMaterialUsage);
}

bool IsMaskingAllowed(UWorld* World, bool bForceNaniteForMasked)
{
	bool bAllowedByWorld = true;

	if (World)
	{
		if (AWorldSettings* WorldSettings = World->GetWorldSettings())
		{
			bAllowedByWorld = WorldSettings->NaniteSettings.bAllowMaskedMaterials;
		}
	}
	
	return (GNaniteAllowMaskedMaterials != 0) && (bAllowedByWorld || bForceNaniteForMasked);
}

bool IsTranslucencyAllowed()
{
	// Runtime switch only; r.Nanite.AllowTranslucency is already folded into IsSupportedBlendMode.
	return GNaniteAllowTranslucentMaterials != 0;
}

EProxyRenderMode GetProxyRenderMode()
{
	return (EProxyRenderMode)GNaniteProxyRenderMode;
}

#if WITH_EDITORONLY_DATA

// The static mesh conversions copy MAX_STATIC_TEXCOORDS UV channels between the two section types
static_assert(MAX_MESH_DATA_TEXCOORDS == MAX_STATIC_TEXCOORDS);

FMeshDataSectionArray BuildMeshSections(const FStaticMeshSectionArray& InSections)
{
	FMeshDataSectionArray Sections;
	Sections.Reserve(InSections.Num());

	for (const FStaticMeshSection& InSection : InSections)
	{
		FMeshDataSection& Section = Sections.Emplace_GetRef();
		FMemory::Memzero(Section);

		Section.Flags = EMeshDataSectionFlags::None;

		if (InSection.bEnableCollision)
		{
			Section.Flags |= EMeshDataSectionFlags::EnableCollision;
		}

		if (InSection.bCastShadow)
		{
			Section.Flags |= EMeshDataSectionFlags::CastShadow;
		}

		if (InSection.bForceOpaque)
		{
			Section.Flags |= EMeshDataSectionFlags::ForceOpaque;
		}

		if (InSection.bAffectDistanceFieldLighting)
		{
			Section.Flags |= EMeshDataSectionFlags::AffectDistanceFieldLighting;
		}

		if (InSection.bVisibleInRayTracing)
		{
			Section.Flags |= EMeshDataSectionFlags::VisibleInRayTracing;
		}

		Section.MaterialIndex = InSection.MaterialIndex;
		Section.FirstIndex = InSection.FirstIndex;
		Section.NumTriangles = InSection.NumTriangles;
		Section.MinVertexIndex = InSection.MinVertexIndex;
		Section.MaxVertexIndex = InSection.MaxVertexIndex;

	#if WITH_EDITORONLY_DATA
		for (uint32 Index = 0; Index < MAX_STATIC_TEXCOORDS; ++Index)
		{
			Section.Weights[Index] = InSection.Weights[Index];
			Section.UVDensities[Index] = InSection.UVDensities[Index];
		}
	#endif
	}

	return Sections;
}

FStaticMeshSectionArray BuildStaticMeshSections(const FMeshDataSectionArray& InSections)
{
	FStaticMeshSectionArray Sections;
	Sections.Reserve(InSections.Num());

	for (const FMeshDataSection& InSection : InSections)
	{
		FStaticMeshSection& Section = Sections.Emplace_GetRef();
		FMemory::Memzero(Section);

		Section.bEnableCollision				= EnumHasAnyFlags(InSection.Flags, EMeshDataSectionFlags::EnableCollision);
		Section.bCastShadow						= EnumHasAnyFlags(InSection.Flags, EMeshDataSectionFlags::CastShadow);
		Section.bForceOpaque					= EnumHasAnyFlags(InSection.Flags, EMeshDataSectionFlags::ForceOpaque);
		Section.bAffectDistanceFieldLighting	= EnumHasAnyFlags(InSection.Flags, EMeshDataSectionFlags::AffectDistanceFieldLighting);
		Section.bVisibleInRayTracing			= EnumHasAnyFlags(InSection.Flags, EMeshDataSectionFlags::VisibleInRayTracing);

		Section.MaterialIndex = InSection.MaterialIndex;
		Section.FirstIndex = InSection.FirstIndex;
		Section.NumTriangles = InSection.NumTriangles;
		Section.MinVertexIndex = InSection.MinVertexIndex;
		Section.MaxVertexIndex = InSection.MaxVertexIndex;

	#if WITH_EDITORONLY_DATA
		for (uint32 Index = 0; Index < MAX_STATIC_TEXCOORDS; ++Index)
		{
			Section.Weights[Index] = InSection.Weights[Index];
			Section.UVDensities[Index] = InSection.UVDensities[Index];
		}
	#endif
	}

	return Sections;
}

#endif // WITH_EDITORONLY_DATA

#if WITH_EDITOR

FMeshDataSectionArray BuildMeshSections(const TConstArrayView<const FSkelMeshSection> InSections)
{
	FMeshDataSectionArray Sections;
	Sections.Reserve(InSections.Num());

	for (const FSkelMeshSection& InSection : InSections)
	{
		FMeshDataSection& Section = Sections.Emplace_GetRef();
		FMemory::Memzero(Section);

		Section.Flags = EMeshDataSectionFlags::None;

		if (InSection.bSelected)
		{
			Section.Flags |= EMeshDataSectionFlags::Selected;
		}

		if (InSection.bDisabled)
		{
			Section.Flags |= EMeshDataSectionFlags::Disabled;
		}

		if (InSection.bRecomputeTangent)
		{
			Section.Flags |= EMeshDataSectionFlags::RecomputeTangents;
		}

		if (InSection.bCastShadow)
		{
			Section.Flags |= EMeshDataSectionFlags::CastShadow;
		}

		if (InSection.bVisibleInRayTracing)
		{
			Section.Flags |= EMeshDataSectionFlags::VisibleInRayTracing;
		}

		if (InSection.bUse16BitBoneIndex)
		{
			Section.Flags |= EMeshDataSectionFlags::Use16BitBoneIndices;
		}

		Section.MaterialIndex	= InSection.MaterialIndex;
		Section.FirstIndex		= InSection.BaseIndex;
		Section.NumTriangles	= InSection.NumTriangles;
		Section.MinVertexIndex	= InSection.BaseVertexIndex;

		check(InSection.NumVertices == InSection.SoftVertices.Num());

		Section.Skinning = MakePimpl<FMeshSkinningData, EPimplPtrMode::DeepCopy>();
		FMeshSkinningData& Skinning = *Section.Skinning;

		Skinning.MaxBoneInfluences					= InSection.MaxBoneInfluences;
		Skinning.RecomputeTangentsVertexMaskChannel	= InSection.RecomputeTangentsVertexMaskChannel;
		Skinning.SoftVertices						= InSection.SoftVertices;
		Skinning.OverlappingVertices				= InSection.OverlappingVertices;
		Skinning.BoneMap							= InSection.BoneMap;
		Skinning.ClothMappingDataLODs				= InSection.ClothMappingDataLODs;
		Skinning.ClothingData						= InSection.ClothingData;
		Skinning.CorrespondClothAssetIndex			= InSection.CorrespondClothAssetIndex;
		Skinning.GenerateUpToLodIndex				= InSection.GenerateUpToLodIndex;
		Skinning.OriginalDataSectionIndex			= InSection.OriginalDataSectionIndex;
		Skinning.ChunkedParentSectionIndex			= InSection.ChunkedParentSectionIndex;
	}

	return Sections;
}

FSkelMeshSectionArray BuildSkeletalMeshSections(const FMeshDataSectionArray& InSections)
{
	FSkelMeshSectionArray Sections;
	Sections.Reserve(InSections.Num());

	for (const FMeshDataSection& InSection : InSections)
	{
		FSkelMeshSection& Section = Sections.Emplace_GetRef();
		FMemory::Memzero(Section);

		Section.bSelected				= EnumHasAnyFlags(InSection.Flags, EMeshDataSectionFlags::Selected);
		Section.bDisabled				= EnumHasAnyFlags(InSection.Flags, EMeshDataSectionFlags::Disabled);
		Section.bRecomputeTangent		= EnumHasAnyFlags(InSection.Flags, EMeshDataSectionFlags::RecomputeTangents);
		Section.bCastShadow				= EnumHasAnyFlags(InSection.Flags, EMeshDataSectionFlags::CastShadow);
		Section.bVisibleInRayTracing	= EnumHasAnyFlags(InSection.Flags, EMeshDataSectionFlags::VisibleInRayTracing);
		Section.bUse16BitBoneIndex		= EnumHasAnyFlags(InSection.Flags, EMeshDataSectionFlags::Use16BitBoneIndices);

		// A section without skinning data keeps the zeroed skinning fields: one built from a static mesh section, or one loaded by
		// Nanite::IBuilderModule::SerializeOutputMeshDataForCache (NaniteBuilder.h), which does not store skinning data.
		if (!InSection.Skinning.IsValid())
		{
			continue;
		}
		const FMeshSkinningData& Skinning = *InSection.Skinning;

		Section.NumVertices = Skinning.SoftVertices.Num();

		Section.MaxBoneInfluences					= Skinning.MaxBoneInfluences;
		Section.RecomputeTangentsVertexMaskChannel	= Skinning.RecomputeTangentsVertexMaskChannel;
		Section.SoftVertices						= Skinning.SoftVertices;
		Section.OverlappingVertices					= Skinning.OverlappingVertices;
		Section.BoneMap								= Skinning.BoneMap;
		Section.ClothMappingDataLODs				= Skinning.ClothMappingDataLODs;
		Section.ClothingData						= Skinning.ClothingData;
		Section.CorrespondClothAssetIndex			= Skinning.CorrespondClothAssetIndex;
		Section.GenerateUpToLodIndex				= Skinning.GenerateUpToLodIndex;
		Section.OriginalDataSectionIndex			= Skinning.OriginalDataSectionIndex;
		Section.ChunkedParentSectionIndex			= Skinning.ChunkedParentSectionIndex;
	}

	return Sections;
}

#endif // WITH_EDITOR

} // namespace Nanite

void Nanite::FSceneProxyBase::GetStreamableRenderAssetInfo(const FBoxSphereBounds& InPrimitiveBounds, TArray<FStreamingRenderAssetPrimitiveInfo>& OutStreamableRenderAssets) const
{

	constexpr float ComponentScaling = 1.0f;
	const EMaterialQualityLevel::Type QualityLevel = GetCurrentMaterialQualityLevelChecked();

	for (const FMaterialSection& Section : MaterialSections)
	{
		// Precache / in-flight proxies can still have a null ShadingMaterialProxy before ResetToDefaultMaterial
		// or ShadingMaterial->GetRenderProxy() has populated the section. Skip defensively rather than
		// deref-crash. The outer UMaterialInterface null check below also tolerates GetMaterialInterface()
		// returning null once we have a proxy.
		if (!Section.ShadingMaterialProxy)
		{
			continue;
		}

		if (const UMaterialInterface* ShadingMaterial = Section.ShadingMaterialProxy->GetMaterialInterface())
		{
			FMeshUVChannelInfo UVChannelData;
			UVChannelData.bInitialized = true;
			UVChannelData.LocalUVDensities[0] = Section.LocalUVDensities[0];
			UVChannelData.LocalUVDensities[1] = Section.LocalUVDensities[1];
			UVChannelData.LocalUVDensities[2] = Section.LocalUVDensities[2];
			UVChannelData.LocalUVDensities[3] = Section.LocalUVDensities[3];

			if (TSharedPtr<const FMaterialCachedTexturesSamplingInfo> CachedSamplingInfo = ShadingMaterial->GetCachedTexturesSamplingInfo())
			{
				UE::MaterialEngine::GetStreamingRenderAssetPrimitiveInfo(*CachedSamplingInfo, InPrimitiveBounds, ComponentScaling, UVChannelData, QualityLevel, OutStreamableRenderAssets);
			}
			else
			{
				// Unexpected - Cache unavailable
				// Skip this material, the streamer won't see this material's textures.
				ensureMsgf(IsRunningCookCommandlet(), TEXT("No cached texture sampling info for material %s; skipping its textures in the streaming report."), *ShadingMaterial->GetName());
			}
		}
	}
}

void Nanite::FSceneProxy::GetStreamableRenderAssetInfo(const FBoxSphereBounds& InPrimitiveBounds, TArray<FStreamingRenderAssetPrimitiveInfo>& OutStreamableRenderAssets) const
{
	Super::GetStreamableRenderAssetInfo(InPrimitiveBounds, OutStreamableRenderAssets);
	
	if (const FLightMap* LightMap = MeshInfo.GetLightMap())
	{
		if (const FLightMap2D* LightMap2D = LightMap->GetLightMap2D())
		{
			uint32 LightMapIndex = AllowHighQualityLightmaps(GetScene().GetFeatureLevel()) ? 0 : 1;
			const FVector2D& Scale = LightMap2D->GetCoordinateScale();
			if (LightMap2D->IsValid(LightMapIndex) && Scale.X > UE_SMALL_NUMBER && Scale.Y > UE_SMALL_NUMBER)
			{
				const float TexelFactor = StaticMesh->GetLightmapUVDensity() / FMath::Min(Scale.X, Scale.Y);
				OutStreamableRenderAssets.Add(FStreamingRenderAssetPrimitiveInfo{const_cast<UTexture2D*>(LightMap2D->GetTexture(LightMapIndex)), InPrimitiveBounds, TexelFactor, PackedRelativeBox_Identity});
				OutStreamableRenderAssets.Add(FStreamingRenderAssetPrimitiveInfo{LightMap2D->GetAOMaterialMaskTexture(), InPrimitiveBounds, TexelFactor, PackedRelativeBox_Identity});
				OutStreamableRenderAssets.Add(FStreamingRenderAssetPrimitiveInfo{LightMap2D->GetSkyOcclusionTexture(), InPrimitiveBounds, TexelFactor, PackedRelativeBox_Identity});
			}
		}
	}

	if (const FShadowMap* ShadowMap = MeshInfo.GetShadowMap())
	{
		if (const FShadowMap2D* ShadowMap2D = ShadowMap->GetShadowMap2D())
		{
			const FVector2D& Scale = ShadowMap2D->GetCoordinateScale();
			const float TexelFactor = StaticMesh->GetLightmapUVDensity() / FMath::Min(Scale.X, Scale.Y);
			if (Scale.X > UE_SMALL_NUMBER && Scale.Y > UE_SMALL_NUMBER)
			{
				OutStreamableRenderAssets.Add(FStreamingRenderAssetPrimitiveInfo{const_cast<UTexture2D*>(ShadowMap2D->GetTexture()), InPrimitiveBounds, TexelFactor, PackedRelativeBox_Identity});
			}
		}
	}
}

TMulticastDelegate<void(const Nanite::FSkinnedSceneProxy*)> Nanite::FSkinnedSceneProxyDelegates::OnCreateRenderThreadResources;
TMulticastDelegate<void(const Nanite::FSkinnedSceneProxy*)> Nanite::FSkinnedSceneProxyDelegates::OnDestroyRenderThreadResources;
