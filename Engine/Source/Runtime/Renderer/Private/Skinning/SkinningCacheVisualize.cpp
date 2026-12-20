// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Skinning/SkinningCache.h"
#include "Skinning/SkinningDeformationInputs.h"

#include "GlobalRenderResources.h"
#include "GlobalShader.h"
#include "PipelineStateCache.h"
#include "ProfilingDebugging/CsvProfiler.h"
#include "RenderGraphBuilder.h"
#include "RenderGraphUtils.h"
#include "Rendering/SkeletalMeshLODRenderData.h"
#include "SceneRendering.h"
#include "ScenePrivate.h"
#include "ScreenDebugCanvas.h"
#include "ScreenPass.h"
#include "SystemTextures.h"
#include "Engine/Engine.h"
#include "GPUSkinCacheVisualizationData.h"
#include "ShowFlags/VisualizeShowFlags.h"

static int32 GSkinningCacheVisualize = 0;
static FAutoConsoleVariableRef CVarSkinningCacheVisualize(
	TEXT("r.Skinning.Cache.Visualize"),
	GSkinningCacheVisualize,
	TEXT("1: shows the instances drawing from the skinning cache, drawn from their cache entries. Green: entry skinned this frame.\n")
	TEXT("Yellow: held (not visible, keeps its last pose). Red: no entry (reference pose). Purple: morphed vertex, white: simulated cloth vertex,\n")
	TEXT("teal: recomputed tangents (these tints override green and yellow).\n")
	TEXT("2: the same instances colored by the LOD they draw (LOD coloration colors).\n")
	TEXT("3: the instances ray traced from the skinning cache, drawn from the entries they trace, and the other instances drawing from the cache.\n")
	TEXT("Gray: not ray traced from the cache. Blue: ray traced from the raster entry. Orange: ray traced from another entry (other LOD or ray tracing only).\n")
	TEXT("Red: no entry (reference pose).\n")
	TEXT("4: the same instances colored by the memory of their entries (GPUSkinCacheVisualization memory thresholds and colors). Gray: no entry.\n")
	TEXT("0: the GPU skin cache view mode (VisualizeGPUSkinCache) shows the instances drawing from the cache over the view: overview as 1, memory as 4, ray tracing LOD offset as 3."),
	ECVF_RenderThreadSafe);

static int32 GSkinningCacheVisualizeOverlay = 1;
static FAutoConsoleVariableRef CVarSkinningCacheVisualizeOverlay(
	TEXT("r.Skinning.Cache.Visualize.Overlay"),
	GSkinningCacheVisualizeOverlay,
	TEXT("1 (default): draws the visualized instances over the rendered view, hidden by scene geometry; meshes with world position offset materials are drawn on top.\n")
	TEXT("0: replaces the view with the visualized instances. The GPU skin cache view mode always draws over the view."),
	ECVF_RenderThreadSafe);

namespace UE::SkinningCache
{
	const FColor VisualizeSkinnedColor(40, 220, 60);
	const FColor VisualizeMorphColor(200, 60, 230);
	const FColor VisualizeClothColor(235, 235, 235);
	const FColor VisualizeRecomputeColor(30, 160, 160);
	const FColor VisualizeHeldColor(250, 200, 30);
	const FColor VisualizeReferencePoseColor(250, 50, 50);
	const FColor VisualizeNotRayTracedColor(140, 140, 140);
	const FColor VisualizeRayTracedFromEntryColor(30, 200, 250);
	const FColor VisualizeRayTracedElsewhereColor(250, 130, 30);

	static uint32 SelectMemoryColor(uint32 NumEntryBytes)
	{
		const bool bSRGB = true;
		const float EntryMB = float(NumEntryBytes) / float(1024 * 1024);
		if (EntryMB < GEngine->GPUSkinCacheVisualizationLowMemoryThresholdInMB)
		{
			return GEngine->GPUSkinCacheVisualizationLowMemoryColor.ToFColor(bSRGB).DWColor();
		}

		if (EntryMB < GEngine->GPUSkinCacheVisualizationHighMemoryThresholdInMB)
		{
			return GEngine->GPUSkinCacheVisualizationMidMemoryColor.ToFColor(bSRGB).DWColor();
		}

		return GEngine->GPUSkinCacheVisualizationHighMemoryColor.ToFColor(bSRGB).DWColor();
	}

	static EVisualizeMode GetVisualizeMode(const FViewInfo& View, const FSkinningCache& Cache)
	{
		if (GSkinningCacheVisualize != 0)
		{
			return EVisualizeMode(FMath::Clamp(GSkinningCacheVisualize, int32(EVisualizeMode::EntryState), int32(EVisualizeMode::Memory)));
		}

		if (!View.Family->EngineShowFlags.As<FVisualizeShowFlags>().VisualizeGPUSkinCache || !Cache.HasPrimitives())
		{
			return EVisualizeMode::None;
		}

		switch (GetGPUSkinCacheVisualizationData().GetActiveModeType())
		{
		case FGPUSkinCacheVisualizationData::FModeType::Overview:
			return EVisualizeMode::EntryState;
		case FGPUSkinCacheVisualizationData::FModeType::Memory:
			return EVisualizeMode::Memory;
		case FGPUSkinCacheVisualizationData::FModeType::RayTracingLODOffset:
			return EVisualizeMode::RayTracingUse;
		default:
			return EVisualizeMode::None;
		}
	}
}

class FSkinningCacheVisualizeVS : public FGlobalShader
{
	DECLARE_GLOBAL_SHADER(FSkinningCacheVisualizeVS);
	SHADER_USE_PARAMETER_STRUCT(FSkinningCacheVisualizeVS, FGlobalShader);

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters)
	{
		return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5) && UE::SkinningCache::IsEnabled(Parameters.Platform);
	}

	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
	{
		FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
		OutEnvironment.SetDefine(TEXT("VF_SUPPORTS_PRIMITIVE_SCENE_DATA"), 1);
	}

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_STRUCT_REF(FViewUniformShaderParameters, View)
		SHADER_PARAMETER_RDG_UNIFORM_BUFFER(FSceneUniformParameters, Scene)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, Instances)
		SHADER_PARAMETER_SRV(Buffer<float>, ReferencePositions)
		SHADER_PARAMETER_RDG_BUFFER_SRV(ByteAddressBuffer, DeformationInputs)
		SHADER_PARAMETER_SRV(Buffer<float4>, ClothMapping)
		SHADER_PARAMETER(FVector3f, MorphColor)
		SHADER_PARAMETER(FVector3f, ClothColor)
		SHADER_PARAMETER(FVector3f, RecomputeColor)
		SHADER_PARAMETER(uint32, FirstInstance)
		SHADER_PARAMETER(uint32, bIsClothSection)
		SHADER_PARAMETER(uint32, bIsRecomputedSection)
		SHADER_PARAMETER(uint32, ClothFirstVertex)
		SHADER_PARAMETER(uint32, ClothMappingOffset)
		SHADER_PARAMETER(uint32, NumClothInfluences)
	END_SHADER_PARAMETER_STRUCT()
};

class FSkinningCacheVisualizePS : public FGlobalShader
{
	DECLARE_GLOBAL_SHADER(FSkinningCacheVisualizePS);
	SHADER_USE_PARAMETER_STRUCT(FSkinningCacheVisualizePS, FGlobalShader);

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters)
	{
		return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5) && UE::SkinningCache::IsEnabled(Parameters.Platform);
	}

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_TEXTURE(Texture2D, SceneDepthTexture)
		SHADER_PARAMETER(FVector2f, OutputViewMin)
		SHADER_PARAMETER(FVector2f, OutputToDepthScale)
		SHADER_PARAMETER(FVector2f, DepthViewMin)
		SHADER_PARAMETER(uint32, bIsOverlay)
		SHADER_PARAMETER(uint32, bTestsSceneDepth)
		RENDER_TARGET_BINDING_SLOTS()
	END_SHADER_PARAMETER_STRUCT()
};

BEGIN_SHADER_PARAMETER_STRUCT(FSkinningCacheVisualizeParameters, )
	SHADER_PARAMETER_STRUCT_INCLUDE(FSkinningCacheVisualizeVS::FParameters, VSParameters)
	SHADER_PARAMETER_STRUCT_INCLUDE(FSkinningCacheVisualizePS::FParameters, PSParameters)
END_SHADER_PARAMETER_STRUCT()

IMPLEMENT_GLOBAL_SHADER(FSkinningCacheVisualizeVS, "/Engine/Private/Skinning/SkinningCacheVisualize.usf", "VisualizeVS", SF_Vertex);
IMPLEMENT_GLOBAL_SHADER(FSkinningCacheVisualizePS, "/Engine/Private/Skinning/SkinningCacheVisualize.usf", "VisualizePS", SF_Pixel);

int32 FSkinningCache::GatherVisualization(
	TFunctionRef<int32(int32 PrimitiveIndex)> GetInstanceSceneDataOffset,
	const FSkinningDeformationInputs* DeformationInputs,
	UE::SkinningCache::EVisualizeMode Mode,
	TArray<FVisualizationDraw>& OutDraws,
	TArray<FUintVector4>& OutInstances) const
{
	TRACE_CPUPROFILER_EVENT_SCOPE(SkinningCache::GatherVisualization);
	using namespace UE::SkinningCache;

	const TArray<FLinearColor>& LODColors = GEngine->LODColorationColors;
	const uint32 SkinnedColor = VisualizeSkinnedColor.DWColor();
	const uint32 HeldColor = VisualizeHeldColor.DWColor();
	const uint32 ReferencePoseColor = VisualizeReferencePoseColor.DWColor();
	const uint32 NotRayTracedColor = VisualizeNotRayTracedColor.DWColor();
	const uint32 NoEntryColor = (Mode == EVisualizeMode::Memory) ? NotRayTracedColor : ReferencePoseColor;
#if RHI_RAYTRACING
	const uint32 RayTracedFromEntryColor = VisualizeRayTracedFromEntryColor.DWColor();
	const uint32 RayTracedElsewhereColor = VisualizeRayTracedElsewhereColor.DWColor();
#endif
	int32 NumEntries = 0;

	for (const TUniquePtr<FPrimitive>& PrimitivePtr : Primitives)
	{
		const FPrimitive& Primitive = *PrimitivePtr;
#if RHI_RAYTRACING
		const bool bDrawsRayTracedPose = (Mode == EVisualizeMode::RayTracingUse) && Primitive.IsSkinnedForRayTracing();
#else
		const bool bDrawsRayTracedPose = false;
#endif
		const bool bIsVisualized = Primitive.IsRasterFromCache() || bDrawsRayTracedPose;
		const int32 InstanceSceneDataOffset = bIsVisualized ? GetInstanceSceneDataOffset(Primitive.PrimitiveIndex) : INDEX_NONE;
		const TConstArrayView<FSkinningCacheInstances::FInstance> PrimitiveInstances = Instances.GetInstances(Primitive.Instances);

		if (InstanceSceneDataOffset == INDEX_NONE || PrimitiveInstances.IsEmpty() || Primitive.NumSlots == 0)
		{
			continue;
		}

		const FSkeletalMeshRenderData& RenderData = Primitive.MeshObject->GetSkeletalMeshRenderData();

		for (int32 LODIndex = 0; LODIndex <= Primitive.MaxLOD; ++LODIndex)
		{
			const FPrimitiveLOD* LOD = Primitive.LODHandles[LODIndex] != INDEX_NONE ? LODs[Primitive.LODHandles[LODIndex]].Get() : nullptr;
			FVisualizationDraw Draw
			{
				  .LODData = &RenderData.LODRenderData[LODIndex]
				, .LODIndex = LODIndex
				, .FirstInstance = uint32(OutInstances.Num())
				, .NumInstances = 0
				, .bTestsSceneDepth = !Primitive.bHasWPO
			};
			TBitArray<SceneRenderingBitArrayAllocator> ReadSlots(false, int32(Primitive.NumSlots));

			const bool bTintsDeformation = (Mode == EVisualizeMode::EntryState) && LOD && (LOD->VertexDeformations != UE::DeformationInputs::EVertexDeformation::None) && DeformationInputs;
			const bool bTintsRecompute = (Mode == EVisualizeMode::EntryState) && LOD && LOD->RecomputeMode != UE::SkinningCache::RecomputeTangents::EMode::Off;
			Draw.RecomputeMode = bTintsRecompute ? LOD->RecomputeMode : UE::SkinningCache::RecomputeTangents::EMode::Off;
			const uint32 MorphDeltaOffset = bTintsDeformation ? DeformationInputs->FindMorphDeltaOffsets(Primitive.PrimitiveIndex, LODIndex).Current : SKINNING_CACHE_NO_MORPH_DELTAS;
			if (bTintsDeformation)
			{
				DeformationInputs->AppendClothSections(Primitive.PrimitiveIndex, LODIndex, Draw.ClothSections);
			}

			for (int32 InstanceIndex = 0; InstanceIndex < PrimitiveInstances.Num(); ++InstanceIndex)
			{
				const FSkinningCacheInstances::FInstance& Instance = PrimitiveInstances[InstanceIndex];
				const uint32 Slot = Instance.Slot;
				int32 DrawnLOD = int32(Instance.LODIndex);

#if RHI_RAYTRACING
				int32 RayTracedLOD = INDEX_NONE;
				if (bDrawsRayTracedPose && Primitive.RayTracing.RayTracedSlots.IsValidIndex(int32(Slot)))
				{
					RayTracedLOD = Primitive.RayTracing.RayTracedSlots[Slot].LODIndex;
				}

				if (RayTracedLOD != INDEX_NONE)
				{
					DrawnLOD = RayTracedLOD;
				}
#endif

				if (DrawnLOD != LODIndex)
				{
					continue;
				}

				uint32 EntryByteOffset = ~0u;
				uint32 Color = NoEntryColor;
				uint32 Flags = 0;

				if (bDrawsRayTracedPose)
				{
#if RHI_RAYTRACING
					if (LOD && RayTracedLOD != INDEX_NONE)
					{
						const UE::SkinningCache::FSlotEntries::FEntry& Entry = LOD->Entries[Slot];
						const bool bIsFromRasterEntry = Primitive.IsRasterFromCache() && (int32(Instance.LODIndex) == RayTracedLOD) && Entry.HasPreviousPose();
						EntryByteOffset = UE::SkinningCache::Layout::GetCurrentPoseOffset(Entry, LOD->NumPoseBytes);
						Color = bIsFromRasterEntry ? RayTracedFromEntryColor : RayTracedElsewhereColor;
						NumEntries += ReadSlots[Slot] ? 0 : 1;
						ReadSlots[Slot] = true;
					}
#endif
				}
				else if (LOD && Slot < Primitive.NumSlots && LOD->Entries[Slot].HasPreviousPose())
				{
					const UE::SkinningCache::FSlotEntries::FEntry& Entry = LOD->Entries[Slot];
					const uint32 EntryStateColor = Entry.bWasSkinnedLastPlan ? SkinnedColor : HeldColor;
					EntryByteOffset = UE::SkinningCache::Layout::GetCurrentPoseOffset(Entry, LOD->NumPoseBytes);
					Color = EntryStateColor;
					if (Mode == EVisualizeMode::RayTracingUse)
					{
						Color = NotRayTracedColor;
					}
					else if (Mode == EVisualizeMode::Memory)
					{
						Color = SelectMemoryColor(Entry.Block.Size);
					}

					Flags |= bTintsDeformation ? SKINNING_CACHE_VISUALIZE_DEFORMATION : 0;
					Flags |= bTintsRecompute ? SKINNING_CACHE_VISUALIZE_RECOMPUTE : 0;
					NumEntries += ReadSlots[Slot] ? 0 : 1;
					ReadSlots[Slot] = true;
				}

				if (Mode == EVisualizeMode::LOD && !LODColors.IsEmpty())
				{
					Color = LODColors[FMath::Min(LODIndex, LODColors.Num() - 1)].ToFColor(true).DWColor();
				}

				const uint32 ColorAndFlags = (Color & SKINNING_CACHE_VISUALIZE_COLOR_MASK) | Flags;
				OutInstances.Add(FUintVector4(uint32(InstanceSceneDataOffset + InstanceIndex), EntryByteOffset, ColorAndFlags, MorphDeltaOffset));
				++Draw.NumInstances;
			}

			if (Draw.NumInstances > 0)
			{
				OutDraws.Add(MoveTemp(Draw));
			}
		}
	}

	return NumEntries;
}

bool UE::SkinningCache::IsVisualizationEnabled(const FSceneViewFamily& ViewFamily)
{
	return GSkinningCacheVisualize != 0 || ViewFamily.EngineShowFlags.As<FVisualizeShowFlags>().VisualizeGPUSkinCache;
}

void UE::SkinningCache::AddVisualizationPass(
	FRDGBuilder& GraphBuilder,
	const FViewInfo& View,
	FRDGTextureRef Output,
	const FSkinningCache& Cache,
	const FSkinningDeformationInputs* DeformationInputs,
	const FScene& Scene)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(SkinningCache::AddVisualizationPass);
	if (View.GetFeatureLevel() < ERHIFeatureLevel::SM5)
	{
		return;
	}

	const EVisualizeMode Mode = GetVisualizeMode(View, Cache);
	if (Mode == EVisualizeMode::None)
	{
		return;
	}

	TArray<FVisualizationDraw> Draws;
	TArray<FUintVector4> Instances;
	const int32 NumEntries = Cache.GatherVisualization([&Scene](int32 PrimitiveIndex)
	{
		const FPrimitiveSceneInfo* SceneInfo = Scene.GetPrimitiveSceneInfo(SceneData::FPrimitiveId{ PrimitiveIndex });
		return SceneInfo ? SceneInfo->GetInstanceSceneDataOffset() : INDEX_NONE;
	}, DeformationInputs, Mode, Draws, Instances);
	CSV_CUSTOM_STAT(SkinningRasterCache, VisualizedEntries, NumEntries, ECsvCustomStatOp::Set);

	const bool bIsShowFlagMode = GSkinningCacheVisualize == 0;
	const bool bIsOverlay = bIsShowFlagMode || GSkinningCacheVisualizeOverlay != 0;
	const FSceneTextures* SceneTextures = View.GetSceneTexturesChecked();
	const bool bTestsSceneDepth = bIsOverlay && SceneTextures != nullptr;
	const FIntRect ViewRect = View.UnscaledViewRect;
	if (!bIsOverlay)
	{
		AddClearRenderTargetPass(GraphBuilder, Output, FLinearColor(0.02f, 0.02f, 0.025f, 1.0f), ViewRect);
	}

	struct FLegendLine
	{
		FString Text;
		FLinearColor Swatch = FLinearColor::Transparent;
	};
	TArray<FLegendLine> Legend;
	if (Mode == EVisualizeMode::LOD)
	{
		int32 MaxLOD = 0;
		for (const FVisualizationDraw& Draw : Draws)
		{
			MaxLOD = FMath::Max(MaxLOD, Draw.LODIndex);
		}

		const TArray<FLinearColor>& LODColors = GEngine->LODColorationColors;
		Legend.Add({ .Text = FString::Printf(TEXT("Skinning cache (r.Skinning.Cache.Visualize 2): the LOD each instance draws, %d entries"), NumEntries) });
		for (int32 LODIndex = 0; LODIndex <= MaxLOD && !LODColors.IsEmpty(); ++LODIndex)
		{
			Legend.Add({ .Text = FString::Printf(TEXT("LOD %d"), LODIndex), .Swatch = LODColors[FMath::Min(LODIndex, LODColors.Num() - 1)].ToFColor(true).ReinterpretAsLinear() });
		}

		Legend.Add({ .Text = TEXT("Colors are LODs here, not cache states.") });
	}
	else if (Mode == EVisualizeMode::RayTracingUse)
	{
		Legend.Add({ .Text = FString::Printf(TEXT("Skinning cache (r.Skinning.Cache.Visualize 3): ray tracing use of each instance, %d entries"), NumEntries) });
		Legend.Add({ .Text = TEXT("Not ray traced from the cache"), .Swatch = VisualizeNotRayTracedColor.ReinterpretAsLinear() });
#if RHI_RAYTRACING
		Legend.Add({ .Text = TEXT("Ray traced from the raster entry"), .Swatch = VisualizeRayTracedFromEntryColor.ReinterpretAsLinear() });
		Legend.Add({ .Text = TEXT("Ray traced from another entry (other LOD or ray tracing only)"), .Swatch = VisualizeRayTracedElsewhereColor.ReinterpretAsLinear() });
#endif
		Legend.Add({ .Text = TEXT("No entry: reference pose (over budget or LOD pending)"), .Swatch = VisualizeReferencePoseColor.ReinterpretAsLinear() });
	}
	else if (Mode == EVisualizeMode::Memory)
	{
		const float LowMB = GEngine->GPUSkinCacheVisualizationLowMemoryThresholdInMB;
		const float HighMB = GEngine->GPUSkinCacheVisualizationHighMemoryThresholdInMB;
		const bool bSRGB = true;
		Legend.Add({ .Text = FString::Printf(TEXT("Skinning cache (r.Skinning.Cache.Visualize 4): entry memory of each instance, %d entries"), NumEntries) });
		Legend.Add({ .Text = FString::Printf(TEXT("Below %.1f MB"), LowMB), .Swatch = GEngine->GPUSkinCacheVisualizationLowMemoryColor.ToFColor(bSRGB).ReinterpretAsLinear() });
		Legend.Add({ .Text = FString::Printf(TEXT("%.1f to %.1f MB"), LowMB, HighMB), .Swatch = GEngine->GPUSkinCacheVisualizationMidMemoryColor.ToFColor(bSRGB).ReinterpretAsLinear() });
		Legend.Add({ .Text = FString::Printf(TEXT("Above %.1f MB"), HighMB), .Swatch = GEngine->GPUSkinCacheVisualizationHighMemoryColor.ToFColor(bSRGB).ReinterpretAsLinear() });
		Legend.Add({ .Text = TEXT("No entry: reference pose (over budget or LOD pending)"), .Swatch = VisualizeNotRayTracedColor.ReinterpretAsLinear() });
	}
	else
	{
		Legend.Add({ .Text = FString::Printf(TEXT("Skinning cache (r.Skinning.Cache.Visualize 1): entry state of each instance, %d entries"), NumEntries) });
		Legend.Add({ .Text = TEXT("Skinned this frame"), .Swatch = VisualizeSkinnedColor.ReinterpretAsLinear() });
		Legend.Add({ .Text = TEXT("Morphed vertex (non-zero morph delta)"), .Swatch = VisualizeMorphColor.ReinterpretAsLinear() });
		Legend.Add({ .Text = TEXT("Simulated cloth vertex"), .Swatch = VisualizeClothColor.ReinterpretAsLinear() });
		Legend.Add({ .Text = TEXT("Recomputed tangents"), .Swatch = VisualizeRecomputeColor.ReinterpretAsLinear() });
		Legend.Add({ .Text = TEXT("Held: not skinned this frame (no view saw the instance), keeps its last pose"), .Swatch = VisualizeHeldColor.ReinterpretAsLinear() });
		Legend.Add({ .Text = TEXT("No entry: reference pose (over budget or LOD pending)"), .Swatch = VisualizeReferencePoseColor.ReinterpretAsLinear() });
	}

	if (!Draws.IsEmpty())
	{
		const FGlobalShaderMap* ShaderMap = GetGlobalShaderMap(View.GetShaderPlatform());
		TShaderMapRef<FSkinningCacheVisualizeVS> VertexShader(ShaderMap);
		TShaderMapRef<FSkinningCacheVisualizePS> PixelShader(ShaderMap);

		FRDGTextureRef Depth = GraphBuilder.CreateTexture(FRDGTextureDesc::Create2D(Output->Desc.Extent, PF_DepthStencil, FClearValueBinding::DepthFar,
			TexCreate_DepthStencilTargetable), TEXT("SkinningCache.VisualizeDepth"));

		FSkinningCacheVisualizeParameters* PassParameters = GraphBuilder.AllocParameters<FSkinningCacheVisualizeParameters>();
		PassParameters->VSParameters.View = View.ViewUniformBuffer;
		PassParameters->VSParameters.Scene = View.GetSceneUniforms().GetBuffer(GraphBuilder);
		PassParameters->VSParameters.Instances = GraphBuilder.CreateSRV(CreateStructuredBuffer(GraphBuilder, TEXT("SkinningCache.VisualizeInstances"), Instances));

		FRDGBufferRef DeformationInputBuffer = DeformationInputs ? DeformationInputs->RegisterStorage(GraphBuilder) : nullptr;
		if (!DeformationInputBuffer)
		{
			DeformationInputBuffer = GSystemTextures.GetDefaultByteAddressBuffer(GraphBuilder, sizeof(uint32));
		}

		PassParameters->VSParameters.DeformationInputs = GraphBuilder.CreateSRV(FRDGBufferSRVDesc(DeformationInputBuffer));
		PassParameters->VSParameters.MorphColor = FVector3f(VisualizeMorphColor.ReinterpretAsLinear());
		PassParameters->VSParameters.ClothColor = FVector3f(VisualizeClothColor.ReinterpretAsLinear());
		PassParameters->VSParameters.RecomputeColor = FVector3f(VisualizeRecomputeColor.ReinterpretAsLinear());
		const FIntRect DepthViewRect = View.ViewRect;
		PassParameters->PSParameters.SceneDepthTexture = bTestsSceneDepth ? SceneTextures->Depth.Resolve : GSystemTextures.GetBlackDummy(GraphBuilder);
		PassParameters->PSParameters.OutputViewMin = FVector2f(ViewRect.Min);
		PassParameters->PSParameters.OutputToDepthScale = FVector2f(DepthViewRect.Size()) / FVector2f(ViewRect.Size());
		PassParameters->PSParameters.DepthViewMin = FVector2f(DepthViewRect.Min);
		PassParameters->PSParameters.bIsOverlay = bIsOverlay ? 1 : 0;
		PassParameters->PSParameters.bTestsSceneDepth = bTestsSceneDepth ? 1 : 0;
		PassParameters->PSParameters.RenderTargets[0] = FRenderTargetBinding(Output, ERenderTargetLoadAction::ELoad);
		PassParameters->PSParameters.RenderTargets.DepthStencil = FDepthStencilBinding(Depth, ERenderTargetLoadAction::EClear, FExclusiveDepthStencil::DepthWrite_StencilNop);

		GraphBuilder.AddPass(
			RDG_EVENT_NAME("SkinningCacheVisualize"),
			PassParameters,
			ERDGPassFlags::Raster,
			[VertexShader, PixelShader, PassParameters, ViewRect, Draws = MoveTemp(Draws)](FRDGAsyncTask, FRHICommandList& RHICmdList)
			{
				FGraphicsPipelineStateInitializer GraphicsPSOInit;
				RHICmdList.ApplyCachedRenderTargets(GraphicsPSOInit);
				RHICmdList.SetViewport(ViewRect.Min.X, ViewRect.Min.Y, 0.0f, ViewRect.Max.X, ViewRect.Max.Y, 1.0f);

				GraphicsPSOInit.DepthStencilState = TStaticDepthStencilState<true, CF_DepthNearOrEqual>::GetRHI();
				GraphicsPSOInit.BlendState = TStaticBlendState<CW_RGB, BO_Add, BF_SourceAlpha, BF_InverseSourceAlpha>::GetRHI();
				GraphicsPSOInit.RasterizerState = TStaticRasterizerState<FM_Solid, CM_None>::GetRHI();
				GraphicsPSOInit.PrimitiveType = PT_TriangleList;
				GraphicsPSOInit.BoundShaderState.VertexDeclarationRHI = GEmptyVertexDeclaration.VertexDeclarationRHI;
				GraphicsPSOInit.BoundShaderState.VertexShaderRHI = VertexShader.GetVertexShader();
				GraphicsPSOInit.BoundShaderState.PixelShaderRHI = PixelShader.GetPixelShader();
				SetGraphicsPipelineState(RHICmdList, GraphicsPSOInit, 0);

				for (const FVisualizationDraw& Draw : Draws)
				{
					const FRawStaticIndexBuffer16or32Interface* IndexBuffer = Draw.LODData->MultiSizeIndexContainer.GetIndexBuffer();
					if (!IndexBuffer || !IndexBuffer->IndexBufferRHI || !Draw.LODData->StaticVertexBuffers.PositionVertexBuffer.GetSRV())
					{
						continue;
					}

					FSkinningCacheVisualizePS::FParameters PSParameters = PassParameters->PSParameters;
					PSParameters.bTestsSceneDepth = (PSParameters.bTestsSceneDepth != 0 && Draw.bTestsSceneDepth) ? 1 : 0;
					SetShaderParameters(RHICmdList, PixelShader, PixelShader.GetPixelShader(), PSParameters);

					FSkinningCacheVisualizeVS::FParameters VSParameters = PassParameters->VSParameters;
					VSParameters.FirstInstance = Draw.FirstInstance;
					VSParameters.ReferencePositions = Draw.LODData->StaticVertexBuffers.PositionVertexBuffer.GetSRV();

					FRHIShaderResourceView* ClothMapping = Draw.LODData->ClothVertexBuffer.GetSRV();
					VSParameters.ClothMapping = ClothMapping ? ClothMapping : VSParameters.ReferencePositions;

					for (const FSkelMeshRenderSection& Section : Draw.LODData->RenderSections)
					{
						if (Section.bDisabled)
						{
							continue;
						}

						const UE::HLSL::FClothSectionHeader* ClothSection = Draw.ClothSections.FindByPredicate([&Section](const UE::HLSL::FClothSectionHeader& Candidate)
						{
							return (Candidate.FirstVertex == Section.BaseVertexIndex) && (Candidate.bHasPose != 0);
						});
						const bool bIsClothSection = ClothMapping && ClothSection;
						const UE::SkinningCache::RecomputeTangents::FSection RecomputeSection =
						{
							  .NumTriangles = Section.NumTriangles
							, .bIsFlagged = Section.bRecomputeTangent
						};

						VSParameters.bIsClothSection = bIsClothSection ? 1 : 0;
						VSParameters.bIsRecomputedSection = UE::SkinningCache::RecomputeTangents::IsSectionRecomputed(Draw.RecomputeMode, RecomputeSection) ? 1 : 0;
						VSParameters.ClothFirstVertex = Section.BaseVertexIndex;
						VSParameters.ClothMappingOffset = bIsClothSection ? ClothSection->MappingOffset : 0;
						VSParameters.NumClothInfluences = bIsClothSection ? ClothSection->NumInfluences : 0;
						SetShaderParameters(RHICmdList, VertexShader, VertexShader.GetVertexShader(), VSParameters);
						RHICmdList.DrawIndexedPrimitive(IndexBuffer->IndexBufferRHI, 0, 0, Draw.LODData->GetNumVertices(), Section.BaseIndex, Section.NumTriangles, Draw.NumInstances);
					}
				}
			});
	}

	AddDrawScreenDebugPass(GraphBuilder, RDG_EVENT_NAME("SkinningCacheVisualizeLegend"), View, FScreenPassRenderTarget(Output, ViewRect, ERenderTargetLoadAction::ELoad),
		[Legend = MoveTemp(Legend)](FScreenDebugCanvas& Canvas)
		{
			const float DPIScale = Canvas.GetDPIScale();
			Canvas.SetBaseTransform(FMatrix(FScaleMatrix(DPIScale) * FScreenDebugCanvas::CalcBaseTransform2D(Canvas.GetViewRect().Width(), Canvas.GetViewRect().Height())));

			constexpr float Left = 20.0f;
			constexpr float SwatchSize = 12.0f;
			constexpr float LineHeight = 18.0f;
			float Y = 40.0f;
			for (const FLegendLine& Line : Legend)
			{
				float TextX = Left;
				if (Line.Swatch.A > 0.0f)
				{
					Canvas.DrawTile(Left, Y + 1.0f, SwatchSize, SwatchSize, Line.Swatch);
					TextX += SwatchSize + 8.0f;
				}

				Canvas.DrawShadowedString(TextX, Y, *Line.Text, FLinearColor::White);
				Y += LineHeight;
			}
		});
}
