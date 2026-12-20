// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Materials/IMaterialHost.h"

#include "ComponentRecreateRenderStateContext.h"
#include "Components/PrimitiveComponent.h"
#include "Engine/Engine.h"
#include "Engine/Font.h"
#include "Engine/Texture.h"
#include "Engine/TextureCollection.h"
#include "Engine/TextureStreamingTypes.h"
#include "Engine/World.h"
#include "EngineModule.h"
#include "GlobalShaderMapCompiling.h"
#include "IndirectVirtualTextureDefinitions.h"
#include "LocalVertexFactory.h"
#include "MaterialCache/IMaterialCacheFieldProvider.h"
#include "MaterialCache/IMaterialCacheTagProvider.h"
#include "Materials/IMaterialBuildHost.h"
#include "Materials/Material.h"
#include "Materials/MaterialCookDeterminism.h"
#include "Materials/MaterialEngineData.h"
#include "Materials/MaterialExpressionHostImpl.h"
#include "Materials/MaterialFunction.h"
#include "Materials/MaterialFunctionHostImpl.h"
#include "Materials/MaterialFunctionInterface.h"
#include "Materials/MaterialFunctionMaterialLayerBlend.h"
#include "Materials/MaterialInstance.h"
#include "Materials/MaterialInstanceConstant.h"
#include "Materials/MaterialInstanceDynamic.h"
#include "Materials/MaterialInterface.h"
#include "Materials/MaterialInterfaceEngineData.h"
#include "Materials/MaterialParameterCollection.h"
#include "Materials/MaterialRenderProxy.h"
#include "Materials/MaterialSharedPrivate.h"
#include "Materials/MaterialTracing.h"
#include "Materials/MaterialUpdateContext.h"
#include "MaterialShader.h"
#include "MaterialShared.h"
#include "PipelineStateCache.h"
#include "PSOPrecache.h"
#include "PSOPrecacheMaterial.h"
#include "PSOPrecacheSettings.h"
#include "RendererInterface.h"
#include "RenderingThread.h"
#include "SceneManagement.h"
#include "SceneProxies/DecalSceneProxy.h"
#include "SceneView.h"
#include "ShaderCompiler.h"
#include "SparseVolumeTexture/SparseVolumeTexture.h"
#include "TextureResource.h"
#include "UObject/UObjectIterator.h"

#if WITH_ODSC
#include "ODSC/ODSCManager.h"
#endif

#if WITH_EDITORONLY_DATA
#include "Materials/MaterialFunctionEditorOnlyData.h"
#endif

#if WITH_EDITOR
#include "Editor/IEditorEngineProvider.h"
#include "MaterialAsyncCacheTracker.h"
#include "Materials/MaterialLayerPaletteUtils.h"
#include "Materials/MaterialInstanceConstantBuildData.h"
#include "Rendering/StaticLightingSystemInterface.h"
#endif

namespace UE::Materials::Private
{

extern void RegisterFallbackProxyDependentImpl(const UE::MaterialInstance::FRenderProxyDependencyContext& Context, const UMaterialInstance& Instance);
extern void FlushFallbackProxyDependentsImpl(UMaterialInstance& Instance);
extern void PurgeFallbackProxyDependentsImpl(const UMaterialInstance& Instance);
extern void MarkFallbackProxyDependentDirtyImpl(UObject& Dependent);

#if WITH_EDITORONLY_DATA
extern void Material_AddBuildDataReferencedObjectsImpl(UMaterial& Material, FReferenceCollector& Collector);
extern bool MaterialInstance_ConsumeLegacySavedCachedDataFlagImpl(UMaterialInstance& Instance);
extern void MaterialInstance_SerializeLegacyOverrideFlagImpl(UMaterialInstance& Instance, FArchive& Ar);
#endif // WITH_EDITORONLY_DATA

#if WITH_EDITOR
extern void FMaterialResource_GatherCustomOutputExpressionsImpl(const FMaterialResource& Resource, TArray<UMaterialExpressionCustomOutput*>& OutCustomOutputs);
extern void FMaterialResource_GatherExpressionsForCustomInterpolatorsImpl(const FMaterialResource& Resource, TArray<UMaterialExpression*>& OutExpressions);

extern bool FMaterial_GetMaterialExpressionSourceImpl(FMaterial& Material, FString& OutSource);
extern void FMaterial_GetPreshaderStatsImpl(const FMaterial& Material, FPreshaderStats& OutStats);
extern EMaterialTranslateValidationFlags FMaterialResource_GetMaterialTranslateValidationFlagsImpl(const FMaterialResource& Resource);
extern bool FMaterialResource_CheckInValidStateForCompilationImpl(const FMaterialResource& Resource, FMaterialCompiler* Compiler);
extern int32 FMaterialResource_CompilePropertyAndSetMaterialPropertyImpl(const FMaterialResource& Resource, EMaterialProperty Property, FMaterialCompiler* Compiler, EShaderFrequency OverrideShaderFrequency, bool bUsePreviousFrameTime);
extern int32 FMaterialResource_CompileCustomAttributeImpl(const FMaterialResource& Resource, const FGuid& AttributeID, FMaterialCompiler* Compiler);
extern bool Material_CanEditChangeImpl(const UMaterial& Material, const FProperty* InProperty);
extern void Material_PostEditChangePropertyImpl(UMaterial& Material, FPropertyChangedEvent& PropertyChangedEvent);
extern void Material_PreSaveEditorImpl(UMaterial& Material, FObjectPreSaveContext ObjectSaveContext);
extern void MaterialInstance_SerializeEditorImpl(UMaterialInstance& Instance, FArchive& Ar);
extern void MaterialInstance_SerializeLegacyStaticParametersImpl(UMaterialInstance& Instance, FArchive& Ar);
extern bool MaterialInstance_CanEditChangeImpl(const UMaterialInstance& Instance, const FProperty* InProperty);
extern void MaterialInstance_PostEditChangePropertyImpl(UMaterialInstance& Instance, FPropertyChangedEvent& PropertyChangedEvent);
extern void MaterialInstance_PreEditUndoImpl(UMaterialInstance& Instance);
extern void MaterialInstance_PostEditUndoImpl(UMaterialInstance& Instance);
extern void MaterialInstance_PostTransactedImpl(UMaterialInstance& Instance, const FTransactionObjectEvent& TransactionEvent);
extern void MaterialInstance_PreSaveEditorImpl(UMaterialInstance& Instance, FObjectPreSaveContext ObjectSaveContext);
#endif // WITH_EDITOR

static struct FEngineMaterialHost final : IMaterialHost
{
	FEngineMaterialHost()
	{
		SetMaterialHost(this);
	}

	virtual void GetVirtualTexture2DLayout(const FVirtualTexture2DResource& Resource, FVirtualTextureProducerHandle& OutProducer, uint32& OutTileSize, uint32& OutBorderSize, bool& OutSRGB, FRHISamplerState*& OutSampler) override
	{
		OutProducer = Resource.GetProducerHandle();
		OutTileSize = Resource.GetTileSize();
		OutBorderSize = Resource.GetBorderSize();
		OutSRGB = Resource.bSRGB;
		OutSampler = Resource.SamplerStateRHI;
	}

	virtual FUintVector4 GetMaterialCacheTagUniformData(const FGuid& TagGuid) override
	{
		return GetRendererModule().GetMaterialCacheTagProvider()->GetUniformData(TagGuid).PackedTableUniform;
	}

	virtual FMaterialCacheTagBindingView GetMaterialCacheTagBindingData(const FGuid& TagGuid) override
	{
		FMaterialCacheTagBindingView Out;
		const FMaterialCacheTagBindingData Data = GetRendererModule().GetMaterialCacheTagProvider()->GetBindingData(TagGuid);
		Out.TagBufferSRV = Data.TagBufferSRV;
		Out.PageTableSRV = Data.PageTableSRV;
		Out.PhysicalTextureSRVs.Append(Data.PhysicalTextureSRVs);
		return Out;
	}

	virtual void GetMaterialCacheFieldUniformData(const UMaterialCacheField* Field, FUintVector4 (&OutPackedEntry)[8]) override
	{
		const FMaterialCacheFieldUniformData Data = GetRendererModule().GetMaterialCacheFieldProvider()->GetUniformData(Field);
		static_assert(sizeof(Data.PackedEntry) == sizeof(OutPackedEntry));
		FMemory::Memcpy(OutPackedEntry, Data.PackedEntry, sizeof(OutPackedEntry));
	}

	virtual void AddMaterialCacheTagInvalidationCallback(const FGuid& TagGuid, void (*Callback)(void*), void* Baton) override
	{
		GetRendererModule().GetMaterialCacheTagProvider()->AddTagSceneInvalidationCallback(TagGuid, Callback, Baton);
	}

	virtual void AddMaterialCacheFieldInvalidationCallback(void (*Callback)(void*), void* Baton) override
	{
		GetRendererModule().GetMaterialCacheFieldProvider()->AddFieldInvalidationCallback(Callback, Baton);
	}

	virtual void RemoveMaterialCacheInvalidationCallbacks(void* Baton) override
	{
		IRendererModule& RendererModule = GetRendererModule();
		RendererModule.GetMaterialCacheTagProvider()->RemoveTagSceneInvalidationCallbacks(Baton);
		RendererModule.GetMaterialCacheFieldProvider()->RemoveFieldInvalidationCallbacks(Baton);
	}

	virtual uint32 AllocateMaterialCachePrimitiveTagOffset() override
	{
		return GetRendererModule().GetMaterialCacheTagProvider()->AllocatePrimitiveTagOffset();
	}

	virtual void FreeMaterialCachePrimitiveTagOffset(uint32 TagOffset) override
	{
		GetRendererModule().GetMaterialCacheTagProvider()->FreePrimitiveTagOffset(TagOffset);
	}

	virtual void OnAllMaterialRenderStateInvalidated() override
	{
		if (GEngine)
		{
			FGlobalComponentRecreateRenderStateContext RecreateContext;
		}
	}

	virtual IAllocatedVirtualTexture* AllocateVirtualTexture(FRHICommandListBase& RHICmdList, const FAllocatedVTDescription& Desc) override
	{
		return GetRendererModule().AllocateVirtualTexture(RHICmdList, Desc);
	}

	virtual IAllocatedVirtualTexture* TryAllocateVirtualTexture(FRHICommandListBase& InRHICmdList, FAllocatedVTDescription const& InDesc, FVTAllocationFallback& OutFallback) override
	{
		return GetRendererModule().TryAllocateVirtualTexture(InRHICmdList, InDesc, OutFallback);
	}

	virtual void DestroyVirtualTexture(IAllocatedVirtualTexture* AllocatedVT) override
	{
		GetRendererModule().DestroyVirtualTexture(AllocatedVT);
	}

	virtual void AddVirtualTextureProducerDestroyedCallback(const FVirtualTextureProducerHandle& Handle, FVTProducerDestroyedFunction* Function, void* Baton) override
	{
		GetRendererModule().AddVirtualTextureProducerDestroyedCallback(Handle, Function, Baton);
	}

	virtual uint32 RemoveAllVirtualTextureProducerDestroyedCallbacks(const void* Baton) override
	{
		return GetRendererModule().RemoveAllVirtualTextureProducerDestroyedCallbacks(Baton);
	}

	virtual void AddVirtualTextureDeferredAllocationCallback(FVTDeferredAllocationFunction* InFunction, void* InBaton) override
	{
		GetRendererModule().AddVirtualTextureDeferredAllocationCallback(InFunction, InBaton);
	}

	virtual void InvalidatePathTracedOutputForMaterialParameter() override
	{
		GetRendererModule().InvalidatePathTracedOutput(PathTracing::EInvalidateReason::UpdateMaterialParameter);
	}

	virtual void NotifyMaterialFallbackProxiesMaterialized(TConstArrayView<const UMaterialInterface*> Instances, bool bInvalidateDependents) override
	{
		GetRendererModule().NotifyMaterialFallbackProxiesMaterialized(Instances, bInvalidateDependents);
	}

	virtual void RegisterFallbackProxyDependent(const UE::MaterialInstance::FRenderProxyDependencyContext& Context, const UMaterialInstance& Instance) override
	{
		RegisterFallbackProxyDependentImpl(Context, Instance);
	}

	virtual void FlushFallbackProxyDependents(UMaterialInstance& Instance) override
	{
		FlushFallbackProxyDependentsImpl(Instance);
	}

	virtual void PurgeFallbackProxyDependents(const UMaterialInstance& Instance) override
	{
		PurgeFallbackProxyDependentsImpl(Instance);
	}

	virtual void MarkFallbackProxyDependentDirty(UObject& Dependent) override
	{
		MarkFallbackProxyDependentDirtyImpl(Dependent);
	}

	virtual uint64 GetActiveMaterialUpdateTraceID() override
	{
#if UE_RENDER_TRACING_ENABLED
		return FMaterialUpdateContext::GetActiveTraceUpdateID();
#else
		return 0;
#endif
	}

	virtual void TraceMaterialUpdateShaderMapsApplied(uint64 MaterialUpdateID, int32 NumMaterials, TConstArrayView<bool> UpdatedFeatureLevels) override
	{
#if UE_RENDER_TRACING_ENABLED
		RenderTracing::MaterialUpdateShaderMapsApplied(MaterialUpdateID, NumMaterials, UpdatedFeatureLevels);
#endif
	}

	virtual void TraceMaterialUpdateMaterial(uint64 MaterialUpdateID, const FMaterial& Material) override
	{
#if UE_RENDER_TRACING_ENABLED
		RenderTracing::MaterialUpdateMaterial(MaterialUpdateID, Material);
#endif
	}

	virtual void PrecachePostLoadPSOs(UMaterialInterface& Material) override
	{
		if (::IsPSOShaderPreloadingEnabled())
		{
			if (Material.IsUIMaterial() || Material.IsDeferredDecal() || Material.IsPostProcessMaterial() || Material.IsLightFunctionMaterial())
			{
				FGraphEventArray Unused;
				PreloadMaterialShaderMap(Material.GetMaterialResource(GMaxRHIShaderPlatform), Unused);
			}
		}
		else if (Material.IsDeferredDecal() || Material.IsUIMaterial() || Material.IsPostProcessMaterial() || Material.IsLightFunctionMaterial())
		{
			TArray<FMaterialPSOPrecacheRequestID> MaterialPSOPrecacheRequestIDs;
			FPSOPrecacheVertexFactoryDataList VertexFactoryDataList;
			VertexFactoryDataList.Add(FPSOPrecacheVertexFactoryData(&FLocalVertexFactory::StaticType));
			if (Material.IsDeferredDecal() && PipelineStateCache::IsPSOPrecachingEnabled())
			{
				VertexFactoryDataList.Add(FDecalSceneProxy::GetBoxPSOPrecacheVertexFactoryData());
			}
			FPSOPrecacheParams PSOPrecacheParams;
			Material.PrecachePSOs(VertexFactoryDataList, PSOPrecacheParams, EPSOPrecachePriority::High, MaterialPSOPrecacheRequestIDs);
		}
	}

	virtual void PrecacheFallbackMaterialPSOs(UMaterialInterface* MaterialInterface) override
	{
		if (!GIsRHIInitialized || (MaterialInterface == nullptr) || !UPSOPrecacheSettingsManager::GetSettings().bAllDefaultMaterialPSOs)
		{
			return;
		}

		if (!PipelineStateCache::IsPSOPrecachingEnabled() && !::IsPSOShaderPreloadingEnabled())
		{
			return;
		}

		TArray<FMaterialPSOPrecacheRequestID> MaterialPrecacheRequestIDs;

		FPSOPrecacheParams PrecachePSOParams;
		PrecachePSOParams.bDefaultMaterial = true;
		PrecachePSOParams.bRequireRTDynamicGeometryUpdate = true;
		FPSOPrecacheVertexFactoryDataList AllVertexFactoryTypes;
		for (TLinkedList<FVertexFactoryType*>::TIterator It(FVertexFactoryType::GetTypeList()); It; It.Next())
		{
			FPSOPrecacheVertexFactoryData VFData;
			VFData.VertexFactoryType = *It;
			AllVertexFactoryTypes.Add(VFData);
		}

		auto PrecachePSOsFn = [&](EComponentMobility::Type Mobility, bool bReverseCulling)
		{
			PrecachePSOParams.SetMovable(IsMovableForPSOPrecache(Mobility));
			PrecachePSOParams.bReverseCulling = bReverseCulling;
			MaterialInterface->PrecachePSOs(AllVertexFactoryTypes, PrecachePSOParams, EPSOPrecachePriority::High, MaterialPrecacheRequestIDs);
		};

		PrecachePSOsFn(EComponentMobility::Static, false);
		PrecachePSOsFn(EComponentMobility::Movable, false);
		PrecachePSOsFn(EComponentMobility::Static, true);
		PrecachePSOsFn(EComponentMobility::Movable, true);
	}

	virtual FMaterialPSOPrecacheRequestID PrecacheMaterialPSOs(ERHIFeatureLevel::Type FeatureLevel, FMaterial* Material, const FPSOPrecacheVertexFactoryData& VertexFactoryData, const FPSOPrecacheParams& PrecachePSOParams, EPSOPrecachePriority Priority, FGraphEventArray& GraphEvents) override
	{
		FMaterialPSOPrecacheParams Params;
		Params.FeatureLevel = FeatureLevel;
		Params.Material = Material;
		Params.VertexFactoryData = VertexFactoryData;
		Params.PrecachePSOParams = PrecachePSOParams;
		return ::PrecacheMaterialPSOs(Params, Priority, GraphEvents);
	}

	virtual void ReleasePSOPrecacheData(TConstArrayView<FMaterialPSOPrecacheRequestID> RequestIDs) override
	{
		TArray<FMaterialPSOPrecacheRequestID> RequestIDsArray(RequestIDs.GetData(), RequestIDs.Num());
		::ReleasePSOPrecacheData(RequestIDsArray);
	}

#if WITH_ODSC
	virtual bool IsODSCActive() override
	{
		return FODSCManager::IsODSCActive();
	}

	virtual FMaterialShaderMap* FindODSCMaterialShaderMap(const FString& MaterialName, const FMaterialShaderMapId& ShaderMapId) override
	{
		return FODSCManager::FindMaterialShaderMap(MaterialName, ShaderMapId);
	}

	virtual void RegisterODSCMaterialShaderMaps(const FString& MaterialName, TConstArrayView<FMaterialShaderMap*> ShaderMaps) override
	{
		TArray<TRefCountPtr<FMaterialShaderMap>> RefShaderMaps;
		RefShaderMaps.Reserve(ShaderMaps.Num());
		for (FMaterialShaderMap* Map : ShaderMaps)
		{
			RefShaderMaps.Add(Map);
		}
		FODSCManager::RegisterMaterialShaderMaps(MaterialName, RefShaderMaps);
	}

	virtual void UnregisterODSCMaterialName(const FMaterial* Material) override
	{
		FODSCManager::UnregisterMaterialName(Material);
	}

	virtual void RegisterODSCMaterialInstance(const UMaterialInstance* Instance) override
	{
		FODSCManager::RegisterMaterialInstance(Instance);
	}

	virtual void UnregisterODSCMaterialInstance(const UMaterialInstance* Instance) override
	{
		FODSCManager::UnregisterMaterialInstance(Instance);
	}

#endif

#if WITH_EDITOR
	virtual void OnMaterialRenderProxyInvalidated(FMaterialRenderProxy* Proxy) override
	{
		FStaticLightingSystemInterface::OnMaterialInvalidated.Broadcast(Proxy);
	}

	virtual bool IsInProcessGameSessionActive() override
	{
		IEditorEngineProvider* EditorEngine = GetEditorEngineProvider();
		return EditorEngine && EditorEngine->IsPlayingSessionInEditor();
	}
#endif
} GEngineMaterialHost;

static struct FEngineMaterialBuildHost final : IMaterialBuildHost
{
	FEngineMaterialBuildHost()
	{
		SetMaterialBuildHost(this);
	}

	virtual bool IsMaterialMapDDCEnabled() override
	{
		return ::IsMaterialMapDDCEnabled();
	}

	virtual bool IsShaderCompilationSkipped() override
	{
		return GShaderCompilingManager && GShaderCompilingManager->IsShaderCompilationSkipped();
	}

	virtual bool AreShaderErrorsFatal() override
	{
		return ::AreShaderErrorsFatal();
	}

	virtual void FinishAllShaderCompilation() override
	{
		if (GShaderCompilingManager)
		{
			GShaderCompilingManager->FinishAllCompilation();
		}
	}

#if WITH_EDITORONLY_DATA
	virtual void Material_AddBuildDataReferencedObjects(UMaterial& Material, FReferenceCollector& Collector) override
	{
		Material_AddBuildDataReferencedObjectsImpl(Material, Collector);
	}

	virtual bool MaterialInstance_ConsumeLegacySavedCachedDataFlag(UMaterialInstance& Instance) override
	{
		return MaterialInstance_ConsumeLegacySavedCachedDataFlagImpl(Instance);
	}

	virtual void MaterialInstance_SerializeLegacyOverrideFlag(UMaterialInstance& Instance, FArchive& Ar) override
	{
		MaterialInstance_SerializeLegacyOverrideFlagImpl(Instance, Ar);
	}
#endif
#if WITH_EDITOR
	virtual void FMaterialResource_GatherCustomOutputExpressions(const FMaterialResource& Resource, TArray<UMaterialExpressionCustomOutput*>& OutCustomOutputs) override
	{
		FMaterialResource_GatherCustomOutputExpressionsImpl(Resource, OutCustomOutputs);
	}

	virtual void FMaterialResource_GatherExpressionsForCustomInterpolators(const FMaterialResource& Resource, TArray<UMaterialExpression*>& OutExpressions) override
	{
		FMaterialResource_GatherExpressionsForCustomInterpolatorsImpl(Resource, OutExpressions);
	}

	virtual void MaterialFunction_PostEditChangeProperty(UMaterialFunction& Function, FPropertyChangedEvent& PropertyChangedEvent) override { MaterialFunction_PostEditChangePropertyImpl(Function, PropertyChangedEvent); }
	virtual UMaterialInterface* MaterialFunction_GetPreviewMaterial(UMaterialFunction& Function) override { return MaterialFunction_GetPreviewMaterialImpl(Function); }
	virtual bool MaterialFunction_ValidateFunctionUsage(UMaterialFunction& Function, FMaterialCompiler* Compiler, const FFunctionExpressionOutput& Output) override { return MaterialFunction_ValidateFunctionUsageImpl(Function, Compiler, Output); }
	virtual int32 MaterialFunction_Compile(UMaterialFunction& Function, FMaterialCompiler* Compiler, const FFunctionExpressionOutput& Output) override { return MaterialFunction_CompileImpl(Function, Compiler, Output); }

	virtual bool FMaterial_GetMaterialExpressionSource(FMaterial& Material, FString& OutSource) override
	{
		return FMaterial_GetMaterialExpressionSourceImpl(Material, OutSource);
	}

	virtual void FMaterial_GetPreshaderStats(const FMaterial& Material, FPreshaderStats& OutStats) override
	{
		FMaterial_GetPreshaderStatsImpl(Material, OutStats);
	}

	virtual EMaterialTranslateValidationFlags FMaterialResource_GetMaterialTranslateValidationFlags(const FMaterialResource& Resource) override
	{
		return FMaterialResource_GetMaterialTranslateValidationFlagsImpl(Resource);
	}

	virtual bool FMaterialResource_CheckInValidStateForCompilation(const FMaterialResource& Resource, FMaterialCompiler* Compiler) override
	{
		return FMaterialResource_CheckInValidStateForCompilationImpl(Resource, Compiler);
	}

	virtual int32 FMaterialResource_CompilePropertyAndSetMaterialProperty(const FMaterialResource& Resource, EMaterialProperty Property, FMaterialCompiler* Compiler, EShaderFrequency OverrideShaderFrequency, bool bUsePreviousFrameTime) override
	{
		return FMaterialResource_CompilePropertyAndSetMaterialPropertyImpl(Resource, Property, Compiler, OverrideShaderFrequency, bUsePreviousFrameTime);
	}

	virtual int32 FMaterialResource_CompileCustomAttribute(const FMaterialResource& Resource, const FGuid& AttributeID, FMaterialCompiler* Compiler) override
	{
		return FMaterialResource_CompileCustomAttributeImpl(Resource, AttributeID, Compiler);
	}

	virtual void AppendMaterialLayerPaletteToShaderMapId(FMaterialLayerPalette const& InPalette, FMaterialShaderMapId& InOutId) override
	{
		UE::MaterialLayers::AppendPaletteToShaderMapId(InPalette, InOutId);
	}

	virtual void AsyncCache_FinishPendingFor(const UMaterialInterface& Interface) override
	{
		FMaterialAsyncCacheTracker::Get().FinishPendingFor(Interface);
	}

	virtual bool AsyncCache_HasPendingShaderMaps(const UMaterialInterface& Interface) override
	{
		const FMaterialAsyncCacheTracker& Tracker = FMaterialAsyncCacheTracker::Get();
		// The per-material queries only work on the game thread. Elsewhere, conservatively report pending while anything is.
		return IsInGameThread()
			? (Tracker.HasPendingDependency(Interface) || Tracker.IsDerivedDataDeferred(Interface))
			: Tracker.GetNumPending() > 0;
	}

	virtual bool AsyncCache_HasPendingDependency(const UMaterialInterface& Interface) override
	{
		return FMaterialAsyncCacheTracker::Get().HasPendingDependency(Interface);
	}

	virtual bool AsyncCache_IsPending(const FMaterial& Material) override
	{
		return FMaterialAsyncCacheTracker::Get().IsPending(Material);
	}

	virtual bool AsyncCache_DeferShaderMapDerivedData(UMaterialInterface& Interface, bool* bOutKeepCurrent) override
	{
		FMaterialAsyncCacheTracker& Tracker = FMaterialAsyncCacheTracker::Get();
		if (Tracker.DeferShaderMapDerivedData(Interface))
		{
			if (bOutKeepCurrent)
			{
				*bOutKeepCurrent = false;
			}
			return true;
		}
		if (bOutKeepCurrent)
		{
			*bOutKeepCurrent = Tracker.HasPendingDependency(Interface);
		}
		return false;
	}

	virtual void AsyncCache_CancelForEdit(const UObject& Object) override
	{
		FMaterialAsyncCacheTracker::Get().CancelForEdit(Object);
	}

	virtual bool AsyncCache_PrepareForResourceCache(UMaterialInterface& Interface, bool bCanRegenerateBaseId) override
	{
		return FMaterialAsyncCacheTracker::Get().PrepareForResourceCache(Interface, bCanRegenerateBaseId);
	}

	virtual void AsyncCache_NotifyResourcesCached(const UMaterialInterface& Interface) override
	{
		FMaterialAsyncCacheTracker::Get().NotifyResourcesCached(Interface);
	}

	virtual bool AsyncCache_EnterAllowPendingScope() override
	{
		return FMaterialAsyncCacheTracker::Get().EnterAllowPendingScope();
	}

	virtual void AsyncCache_LeaveAllowPendingScope(bool bActive) override
	{
		FMaterialAsyncCacheTracker::Get().LeaveAllowPendingScope(bActive);
	}

	virtual bool AsyncCache_EnterResourceCacheScope(const UMaterialInterface& Owner) override
	{
		return FMaterialAsyncCacheTracker::Get().EnterResourceCacheScope(Owner);
	}

	virtual void AsyncCache_LeaveResourceCacheScope(const UMaterialInterface& Owner, bool bAddedOwner) override
	{
		FMaterialAsyncCacheTracker::Get().LeaveResourceCacheScope(Owner, bAddedOwner);
	}

	virtual void MaterialFunctionInterface_ForceRecompileForRendering(UMaterialFunctionInterface& Function, FMaterialUpdateContext& UpdateContext, UMaterial* InPreviewMaterial) override
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(UMaterialFunctionInterface::ForceRecompileForRendering);

		//@todo - recreate guid only when needed, not when a comment changes
		Function.StateId = CookDeterminism::NewGuid(Function.GetPathName(), CookDeterminism::ESeed::Compile);

		// Go through all materials in memory and recompile them if they use this function
		for (TObjectIterator<UMaterialInterface> It(/*AdditionalExclusionFlags = */RF_ClassDefaultObject, /*InInternalExclusionFlags = */EInternalObjectFlags::Garbage); It; ++It)
		{
			UMaterialInterface* CurrentMaterialInterface = *It;
			if (CurrentMaterialInterface == InPreviewMaterial)
			{
				continue;
			}

			bool bRecompile = false;

			// Preview materials often use expressions for rendering that are not in their Expressions array,
			// And therefore their MaterialFunctionInfos are not up to date.
			// However we don't want to trigger this if the Material is a preview material itself. This can now be the case with thumbnail preview materials for material functions.
			if (InPreviewMaterial && !InPreviewMaterial->bIsPreviewMaterial)
			{
				UMaterial* CurrentMaterial = Cast<UMaterial>(CurrentMaterialInterface);
				if (CurrentMaterial && CurrentMaterial->bIsPreviewMaterial)
				{
					bRecompile = true;
				}
			}

			if (!bRecompile)
			{
				UMaterialFunctionInterface* Self = &Function;
				CurrentMaterialInterface->IterateDependentFunctions(
					[Self, &bRecompile](UMaterialFunctionInterface* InFunction)
					{
						if (InFunction == Self)
						{
							bRecompile = true;
							return false;
						}
						return true;
					});
			}

			if (bRecompile)
			{
				// Propagate the change to this material
				UpdateContext.AddMaterialInterface(CurrentMaterialInterface);
				CurrentMaterialInterface->ForceRecompileForRendering(EMaterialShaderPrecompileMode::None);
			}
		}
	}

	virtual bool Material_CanEditChange(const UMaterial& Material, const FProperty* InProperty) override
	{
		return Material_CanEditChangeImpl(Material, InProperty);
	}

	virtual void Material_PostEditChangeProperty(UMaterial& Material, FPropertyChangedEvent& PropertyChangedEvent) override
	{
		Material_PostEditChangePropertyImpl(Material, PropertyChangedEvent);
	}

	virtual void Material_PreSaveEditor(UMaterial& Material, FObjectPreSaveContext ObjectSaveContext) override
	{
		Material_PreSaveEditorImpl(Material, ObjectSaveContext);
	}

	virtual void MaterialInstance_SerializeEditor(UMaterialInstance& Instance, FArchive& Ar) override
	{
		MaterialInstance_SerializeEditorImpl(Instance, Ar);
	}

	virtual void MaterialInstance_SerializeLegacyStaticParameters(UMaterialInstance& Instance, FArchive& Ar) override
	{
		MaterialInstance_SerializeLegacyStaticParametersImpl(Instance, Ar);
	}

	virtual bool MaterialInstance_CanEditChange(const UMaterialInstance& Instance, const FProperty* InProperty) override
	{
		return MaterialInstance_CanEditChangeImpl(Instance, InProperty);
	}

	virtual void MaterialInstance_PostEditChangeProperty(UMaterialInstance& Instance, FPropertyChangedEvent& PropertyChangedEvent) override
	{
		MaterialInstance_PostEditChangePropertyImpl(Instance, PropertyChangedEvent);
	}

	virtual void MaterialInstance_PreEditUndo(UMaterialInstance& Instance) override
	{
		MaterialInstance_PreEditUndoImpl(Instance);
	}

	virtual void MaterialInstance_PostEditUndo(UMaterialInstance& Instance) override
	{
		MaterialInstance_PostEditUndoImpl(Instance);
	}

	virtual void MaterialInstance_PostTransacted(UMaterialInstance& Instance, const FTransactionObjectEvent& TransactionEvent) override
	{
		MaterialInstance_PostTransactedImpl(Instance, TransactionEvent);
	}

	virtual void MaterialInstance_PreSaveEditor(UMaterialInstance& Instance, FObjectPreSaveContext ObjectSaveContext) override
	{
		MaterialInstance_PreSaveEditorImpl(Instance, ObjectSaveContext);
	}

	virtual void RegenerateMICParameterStateId(UMaterialInstanceConstant& MIC) override
	{
		MIC.GetPartial<FMaterialInstanceConstantBuildData>().ParameterStateId = FGuid::NewGuid();
	}

	virtual int32 MaterialCompiler_Error(FMaterialCompiler& Compiler, const TCHAR* Message) override { return MaterialCompiler_ErrorImpl(Compiler, Message); }
	virtual FSubstrateOperator* MaterialExpression_SubstrateTopologyFromCompiler(UMaterialExpression& Expression, FMaterialCompiler& Compiler, UMaterialExpression* Parent, int32 OutputIndex) override { return MaterialExpression_SubstrateTopologyFromCompilerImpl(Expression, Compiler, Parent, OutputIndex); }
	virtual void MaterialExpression_BuildUnsupported(UMaterialExpression& Expression, FMaterialEmitter& Emitter) override { MaterialExpression_BuildUnsupportedImpl(Expression, Emitter); }
	virtual int32 ExpressionInput_Compile(FExpressionInput& Input, FMaterialCompiler& Compiler) override { return ExpressionInput_CompileImpl(Input, Compiler); }
	virtual int32 MaterialInput_CompileWithDefault(FMaterialAttributesInput& Input, FMaterialCompiler& Compiler, const FGuid& AttributeID) override { return MaterialInput_CompileWithDefaultImpl(Input, Compiler, AttributeID); }
	virtual bool IsExpressionClassPermitted(const UClass& Class) override { return IsExpressionClassPermittedImpl(Class); }
	virtual void MaterialExpression_PostEditChangeProperty(UMaterialExpression& Expression, FPropertyChangedEvent& PropertyChangedEvent) override { MaterialExpression_PostEditChangePropertyImpl(Expression, PropertyChangedEvent); }
	virtual bool MaterialExpression_GetGraphNodeTitle(const UMaterialExpression& Expression, FString& OutTitle) override { return MaterialExpression_GetGraphNodeTitleImpl(Expression, OutTitle); }
#endif
} GEngineMaterialBuildHost;

} // namespace UE::Materials::Private
