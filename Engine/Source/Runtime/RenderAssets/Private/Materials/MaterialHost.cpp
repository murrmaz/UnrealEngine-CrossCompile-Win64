// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Materials/IMaterialHost.h"
#include "Materials/IMaterialBuildHost.h"
#include "Materials/IMaterialCompileHost.h"
#include "Materials/IMaterialCookHost.h"
#include "Materials/IMaterialEditorOnlyDataHost.h"

#include "MaterialCacheDefinitions.h"
#include "MaterialDomain.h"
#include "Materials/Material.h"
#include "Materials/MaterialFunction.h"
#include "Materials/MaterialInterface.h"
#include "MaterialShared.h"
#include "RHI.h"
#include "UObject/ObjectSaveContext.h"
#include "UObject/UE5ReleaseStreamObjectVersion.h"
#include "VirtualTexturing.h"
#if WITH_EDITOR
#include "UObject/ObjectMacros.h"
#endif

namespace UE::Materials
{

// Safe no-op hosts for processes running without Engine / shader compilation / cooking.
static struct FDefaultMaterialHost final : IMaterialHost
{
	virtual void GetVirtualTexture2DLayout(const FVirtualTexture2DResource&, FVirtualTextureProducerHandle& OutProducer, uint32& OutTileSize, uint32& OutBorderSize, bool& OutSRGB, FRHISamplerState*& OutSampler) override
	{
		OutProducer = FVirtualTextureProducerHandle();
		OutTileSize = 0;
		OutBorderSize = 0;
		OutSRGB = false;
		OutSampler = nullptr;
	}

	virtual FUintVector4 GetMaterialCacheTagUniformData(const FGuid&) override { return FUintVector4(ForceInitToZero); }
	virtual FMaterialCacheTagBindingView GetMaterialCacheTagBindingData(const FGuid&) override { return FMaterialCacheTagBindingView(); }
	virtual void GetMaterialCacheFieldUniformData(const UMaterialCacheField*, FUintVector4 (&OutPackedEntry)[8]) override
	{
		for (FUintVector4& Entry : OutPackedEntry)
		{
			Entry = FUintVector4(ForceInitToZero);
		}
	}
	virtual void AddMaterialCacheTagInvalidationCallback(const FGuid&, void (*)(void*), void*) override {}
	virtual void AddMaterialCacheFieldInvalidationCallback(void (*)(void*), void*) override {}
	virtual void RemoveMaterialCacheInvalidationCallbacks(void*) override {}
	virtual uint32 AllocateMaterialCachePrimitiveTagOffset() override { return MATERIAL_CACHE_FIELD_INVALID_TAG; }
	virtual void FreeMaterialCachePrimitiveTagOffset(uint32) override {}

	virtual void OnAllMaterialRenderStateInvalidated() override {}

	virtual IAllocatedVirtualTexture* AllocateVirtualTexture(FRHICommandListBase&, const FAllocatedVTDescription&) override { return nullptr; }
	virtual IAllocatedVirtualTexture* TryAllocateVirtualTexture(FRHICommandListBase&, FAllocatedVTDescription const&, FVTAllocationFallback&) override { return nullptr; }
	virtual void DestroyVirtualTexture(IAllocatedVirtualTexture*) override {}
	virtual void AddVirtualTextureProducerDestroyedCallback(const FVirtualTextureProducerHandle&, FVTProducerDestroyedFunction*, void*) override {}
	virtual uint32 RemoveAllVirtualTextureProducerDestroyedCallbacks(const void*) override { return 0; }
	virtual void AddVirtualTextureDeferredAllocationCallback(FVTDeferredAllocationFunction*, void*) override {}
	virtual void InvalidatePathTracedOutputForMaterialParameter() override {}
	virtual void NotifyMaterialFallbackProxiesMaterialized(TConstArrayView<const UMaterialInterface*>, bool) override {}

	virtual void RegisterFallbackProxyDependent(const UE::MaterialInstance::FRenderProxyDependencyContext&, const UMaterialInstance&) override {}
	virtual void FlushFallbackProxyDependents(UMaterialInstance&) override {}
	virtual void PurgeFallbackProxyDependents(const UMaterialInstance&) override {}
	virtual void MarkFallbackProxyDependentDirty(UObject&) override {}

	virtual uint64 GetActiveMaterialUpdateTraceID() override { return 0; }
	virtual void TraceMaterialUpdateShaderMapsApplied(uint64, int32, TConstArrayView<bool>) override {}
	virtual void TraceMaterialUpdateMaterial(uint64, const FMaterial&) override {}

	virtual void PrecachePostLoadPSOs(UMaterialInterface&) override {}
	virtual void PrecacheFallbackMaterialPSOs(UMaterialInterface*) override {}
	virtual FMaterialPSOPrecacheRequestID PrecacheMaterialPSOs(ERHIFeatureLevel::Type, FMaterial*, const FPSOPrecacheVertexFactoryData&, const FPSOPrecacheParams&, EPSOPrecachePriority, FGraphEventArray&) override { return INDEX_NONE; }
	virtual void ReleasePSOPrecacheData(TConstArrayView<FMaterialPSOPrecacheRequestID>) override {}
#if WITH_ODSC
	virtual bool IsODSCActive() override { return false; }
	virtual FMaterialShaderMap* FindODSCMaterialShaderMap(const FString&, const FMaterialShaderMapId&) override { return nullptr; }
	virtual void RegisterODSCMaterialShaderMaps(const FString&, TConstArrayView<FMaterialShaderMap*>) override {}
	virtual void UnregisterODSCMaterialName(const FMaterial*) override {}
	virtual void RegisterODSCMaterialInstance(const UMaterialInstance*) override {}
	virtual void UnregisterODSCMaterialInstance(const UMaterialInstance*) override {}
#endif

#if WITH_EDITOR
	virtual void OnMaterialRenderProxyInvalidated(FMaterialRenderProxy*) override {}
	virtual bool IsInProcessGameSessionActive() override { return false; }
#endif
} GDefaultMaterialHost;

static IMaterialHost* GMaterialHost = &GDefaultMaterialHost;

void SetMaterialHost(IMaterialHost* Host)
{
	GMaterialHost = Host ? Host : &GDefaultMaterialHost;
}

IMaterialHost& GetMaterialHost()
{
	return *GMaterialHost;
}

// Default build host: IsMaterialMapDDCEnabled() returns false so a process without a build host never attempts PostLoad compilation.
static struct FDefaultMaterialBuildHost final : IMaterialBuildHost
{
	virtual bool IsMaterialMapDDCEnabled() override { return false; }
	virtual bool IsShaderCompilationSkipped() override { return true; }
	virtual bool AreShaderErrorsFatal() override { return false; }
	virtual void FinishAllShaderCompilation() override {}

#if WITH_EDITORONLY_DATA
	virtual void Material_AddBuildDataReferencedObjects(UMaterial&, FReferenceCollector&) override {}

	virtual bool MaterialInstance_ConsumeLegacySavedCachedDataFlag(UMaterialInstance&) override { return false; }
	virtual void MaterialInstance_SerializeLegacyOverrideFlag(UMaterialInstance&, FArchive&) override
	{
		checkf(false, TEXT("MaterialInstance_SerializeLegacyOverrideFlag requires a registered IMaterialBuildHost"));
	}
#endif // WITH_EDITORONLY_DATA

#if WITH_EDITOR
	virtual void FMaterialResource_GatherCustomOutputExpressions(const FMaterialResource&, TArray<UMaterialExpressionCustomOutput*>&) override {}
	virtual void FMaterialResource_GatherExpressionsForCustomInterpolators(const FMaterialResource&, TArray<UMaterialExpression*>&) override {}

	virtual void MaterialFunction_PostEditChangeProperty(UMaterialFunction&, FPropertyChangedEvent&) override {}
	virtual UMaterialInterface* MaterialFunction_GetPreviewMaterial(UMaterialFunction&) override { return nullptr; }
	virtual bool MaterialFunction_ValidateFunctionUsage(UMaterialFunction&, FMaterialCompiler*, const FFunctionExpressionOutput&) override { return true; }
	virtual int32 MaterialFunction_Compile(UMaterialFunction&, FMaterialCompiler*, const FFunctionExpressionOutput&) override { return INDEX_NONE; }

	virtual bool FMaterial_GetMaterialExpressionSource(FMaterial&, FString&) override { return false; }
	virtual void FMaterial_GetPreshaderStats(const FMaterial&, FPreshaderStats&) override {}

	virtual EMaterialTranslateValidationFlags FMaterialResource_GetMaterialTranslateValidationFlags(const FMaterialResource&) override { return static_cast<EMaterialTranslateValidationFlags>(0); }
	virtual bool FMaterialResource_CheckInValidStateForCompilation(const FMaterialResource&, FMaterialCompiler*) override { return true; }
	virtual int32 FMaterialResource_CompilePropertyAndSetMaterialProperty(const FMaterialResource&, EMaterialProperty, FMaterialCompiler*, EShaderFrequency, bool) override { return INDEX_NONE; }
	virtual int32 FMaterialResource_CompileCustomAttribute(const FMaterialResource&, const FGuid&, FMaterialCompiler*) override { return INDEX_NONE; }
	virtual void AppendMaterialLayerPaletteToShaderMapId(FMaterialLayerPalette const&, FMaterialShaderMapId&) override {}

	virtual void AsyncCache_FinishPendingFor(const UMaterialInterface&) override {}
	virtual bool AsyncCache_HasPendingShaderMaps(const UMaterialInterface&) override { return false; }
	virtual bool AsyncCache_HasPendingDependency(const UMaterialInterface&) override { return false; }
	virtual bool AsyncCache_IsPending(const FMaterial&) override { return false; }
	virtual bool AsyncCache_DeferShaderMapDerivedData(UMaterialInterface&, bool* bOutKeepCurrent) override
	{
		if (bOutKeepCurrent)
		{
			*bOutKeepCurrent = false;
		}
		return false;
	}
	virtual void AsyncCache_CancelForEdit(const UObject&) override {}
	virtual bool AsyncCache_PrepareForResourceCache(UMaterialInterface&, bool) override { return false; }
	virtual void AsyncCache_NotifyResourcesCached(const UMaterialInterface&) override {}
	virtual bool AsyncCache_EnterAllowPendingScope() override { return false; }
	virtual void AsyncCache_LeaveAllowPendingScope(bool) override {}
	virtual bool AsyncCache_EnterResourceCacheScope(const UMaterialInterface&) override { return false; }
	virtual void AsyncCache_LeaveResourceCacheScope(const UMaterialInterface&, bool) override {}

	virtual void MaterialFunctionInterface_ForceRecompileForRendering(UMaterialFunctionInterface&, FMaterialUpdateContext&, UMaterial*) override {}

	virtual bool Material_CanEditChange(const UMaterial&, const FProperty*) override { return true; }
	virtual void Material_PostEditChangeProperty(UMaterial&, FPropertyChangedEvent&) override {}
	virtual void Material_PreSaveEditor(UMaterial&, FObjectPreSaveContext) override {}

	virtual void MaterialInstance_SerializeEditor(UMaterialInstance&, FArchive& Ar) override
	{
		// Modern saves and CDO DeclareCustomVersions serialize no additional data here; only legacy loading requires the build host.
		checkf(!Ar.IsLoading() || Ar.CustomVer(FUE5ReleaseStreamObjectVersion::GUID) >= FUE5ReleaseStreamObjectVersion::MaterialLayerStacksAreNotParameters,
			TEXT("MaterialInstance_SerializeEditor requires a registered IMaterialBuildHost for legacy material instance archives"));
	}
	virtual void MaterialInstance_SerializeLegacyStaticParameters(UMaterialInstance&, FArchive&) override
	{
		checkf(false, TEXT("MaterialInstance_SerializeLegacyStaticParameters requires a registered IMaterialBuildHost"));
	}
	virtual bool MaterialInstance_CanEditChange(const UMaterialInstance&, const FProperty*) override { return true; }
	virtual void MaterialInstance_PostEditChangeProperty(UMaterialInstance&, FPropertyChangedEvent&) override {}
	virtual void MaterialInstance_PreEditUndo(UMaterialInstance&) override {}
	virtual void MaterialInstance_PostEditUndo(UMaterialInstance&) override {}
	virtual void MaterialInstance_PostTransacted(UMaterialInstance&, const FTransactionObjectEvent&) override {}
	virtual void MaterialInstance_PreSaveEditor(UMaterialInstance&, FObjectPreSaveContext) override {}

	virtual void RegenerateMICParameterStateId(UMaterialInstanceConstant&) override {}

	// A material compiler, an emitter and graph nodes only exist with Engine, so the calls that take one are never made here.
	virtual int32 MaterialCompiler_Error(FMaterialCompiler&, const TCHAR*) override { return INDEX_NONE; }
	virtual FSubstrateOperator* MaterialExpression_SubstrateTopologyFromCompiler(UMaterialExpression&, FMaterialCompiler&, UMaterialExpression*, int32) override { return nullptr; }
	virtual void MaterialExpression_BuildUnsupported(UMaterialExpression&, FMaterialEmitter&) override {}
	virtual int32 ExpressionInput_Compile(FExpressionInput&, FMaterialCompiler&) override { return INDEX_NONE; }
	virtual int32 MaterialInput_CompileWithDefault(FMaterialAttributesInput&, FMaterialCompiler&, const FGuid&) override { return INDEX_NONE; }
	virtual bool IsExpressionClassPermitted(const UClass&) override { return true; }
	virtual void MaterialExpression_PostEditChangeProperty(UMaterialExpression&, FPropertyChangedEvent&) override {}
	virtual bool MaterialExpression_GetGraphNodeTitle(const UMaterialExpression&, FString&) override { return false; }
#endif // WITH_EDITOR
} GDefaultMaterialBuildHost;

static IMaterialBuildHost* GMaterialBuildHost = &GDefaultMaterialBuildHost;

void SetMaterialBuildHost(IMaterialBuildHost* Host)
{
	GMaterialBuildHost = Host ? Host : &GDefaultMaterialBuildHost;
}

IMaterialBuildHost& GetMaterialBuildHost()
{
	return *GMaterialBuildHost;
}

#if WITH_EDITORONLY_DATA
static struct FDefaultMaterialEditorOnlyDataHost final : IMaterialEditorOnlyDataHost
{
	virtual const UClass* GetEditorOnlyDataClass(const UMaterialInterface&) override { return nullptr; }
	virtual const UClass* GetEditorOnlyDataClass(const UMaterialFunctionInterface&) override { return nullptr; }

	virtual UObject* GetEditorOnlyDataObject(const UMaterialInterface&) override { return nullptr; }
	virtual UObject* GetEditorOnlyDataObject(const UMaterialFunctionInterface&) override { return nullptr; }
	virtual void SetEditorOnlyDataObject(UMaterialFunctionInterface&, UObject*) override {}

	virtual UMaterialInterfaceEditorOnlyData* GetMaterialInterfaceEditorOnlyData(const UMaterialInterface&) override { return nullptr; }
	virtual UMaterialInstanceEditorOnlyData* GetMaterialInstanceEditorOnlyData(const UMaterialInstance&) override { return nullptr; }
	virtual UMaterialEditorOnlyData* GetMaterialEditorOnlyData(const UMaterial&) override { return nullptr; }
	virtual UMaterialFunctionInterfaceEditorOnlyData* GetMaterialFunctionInterfaceEditorOnlyData(const UMaterialFunctionInterface&) override { return nullptr; }
	virtual UMaterialFunctionEditorOnlyData* GetMaterialFunctionEditorOnlyData(const UMaterialFunction&) override { return nullptr; }

	virtual FStaticParameterSetEditorOnlyData* GetMaterialInstanceStaticParameters(const UMaterialInstance&) override { return nullptr; }
	virtual void SetCachedExpressionData(UMaterialInterface&, const TSharedPtr<FMaterialCachedExpressionEditorOnlyData>&) override {}
	virtual TConstArrayView<TObjectPtr<UMaterialExpression>> GetMaterialFunctionExpressions(const UMaterialFunctionEditorOnlyData&) override { return {}; }
} GDefaultMaterialEditorOnlyDataHost;

static IMaterialEditorOnlyDataHost* GMaterialEditorOnlyDataHost = &GDefaultMaterialEditorOnlyDataHost;

void SetMaterialEditorOnlyDataHost(IMaterialEditorOnlyDataHost* Host)
{
	GMaterialEditorOnlyDataHost = Host ? Host : &GDefaultMaterialEditorOnlyDataHost;
}

IMaterialEditorOnlyDataHost& GetMaterialEditorOnlyDataHost()
{
	return *GMaterialEditorOnlyDataHost;
}

FString GetEditorOnlyDataName(const TCHAR* OwnerName)
{
	return FString::Printf(TEXT("%sEditorOnlyData"), OwnerName);
}
#endif // WITH_EDITORONLY_DATA

#if WITH_EDITOR
static struct FDefaultMaterialCookHost final : IMaterialCookHost
{
	virtual void IncrementMaterialCookStat() override {}
	virtual void HashMaterialStaticClassDependenciesForCook(FAppendToClassSchemaContext&) override {}
	virtual void GetCookedCacheMaterialResources(const UMaterialInterface&, TArray<const FMaterialResource*, TInlineAllocator<4>>&) override {}
	virtual void SerializeInlineShaderMapsForCook(UMaterialInterface& Material, FArchive& Ar, TArray<FMaterialResource>& OutLoadedResources) override
	{
		checkf(!Ar.IsCooking(), TEXT("SerializeInlineShaderMapsForCook requires a registered IMaterialCookHost when cooking"));
		UE::MaterialInterface::Private::SerializeInlineShaderMaps(Ar, OutLoadedResources, Material.GetFName());
	}
	virtual void AddCookedMaterialResourceReferences(UMaterial&, FReferenceCollector&) override {}
	virtual void DumpCookedMaterialResourcesDebugInfo(const UMaterialInterface&, FOutputDevice&) override {}

	virtual void Material_OnCookEvent(UMaterial&, UE::Cook::ECookEvent, UE::Cook::FCookEventContext&) override
	{
		checkf(false, TEXT("Material_OnCookEvent requires a registered IMaterialCookHost"));
	}
	virtual void Material_BeginCacheForCookedPlatformData(UMaterial&, const ITargetPlatform*) override
	{
		checkf(false, TEXT("Material_BeginCacheForCookedPlatformData requires a registered IMaterialCookHost"));
	}
	virtual bool Material_IsCachedCookedPlatformDataLoaded(UMaterial&, const ITargetPlatform*) override
	{
		checkf(false, TEXT("Material_IsCachedCookedPlatformDataLoaded requires a registered IMaterialCookHost"));
		return true;
	}
	virtual void Material_ClearCachedCookedPlatformData(UMaterial&, const ITargetPlatform*) override {}
	virtual void Material_ClearAllCachedCookedPlatformData(UMaterial&) override {}
	virtual void Material_SaveShaderStableKeysInner(UMaterial&, const ITargetPlatform*, const FStableShaderKeyAndValue&) override
	{
		checkf(false, TEXT("Material_SaveShaderStableKeysInner requires a registered IMaterialCookHost"));
	}
	virtual void Material_AppendCompileStateDebugInfo(const UMaterial&, FStringBuilderBase&) override {}
	virtual void Material_CacheResourceShadersForCooking(UMaterial&, EShaderPlatform, TArray<FMaterialResourceForCooking>&, const ITargetPlatform*, bool) override
	{
		checkf(false, TEXT("Material_CacheResourceShadersForCooking requires a registered IMaterialCookHost"));
	}

	virtual void MaterialInstance_OnCookEvent(UMaterialInstance&, UE::Cook::ECookEvent, UE::Cook::FCookEventContext&) override
	{
		checkf(false, TEXT("MaterialInstance_OnCookEvent requires a registered IMaterialCookHost"));
	}
	virtual void MaterialInstance_BeginCacheForCookedPlatformData(UMaterialInstance&, const ITargetPlatform*) override
	{
		checkf(false, TEXT("MaterialInstance_BeginCacheForCookedPlatformData requires a registered IMaterialCookHost"));
	}
	virtual bool MaterialInstance_IsCachedCookedPlatformDataLoaded(UMaterialInstance&, const ITargetPlatform*) override
	{
		checkf(false, TEXT("MaterialInstance_IsCachedCookedPlatformDataLoaded requires a registered IMaterialCookHost"));
		return true;
	}
	virtual void MaterialInstance_ClearCachedCookedPlatformData(UMaterialInstance&, const ITargetPlatform*) override {}
	virtual void MaterialInstance_ClearAllCachedCookedPlatformData(UMaterialInstance&) override {}
	virtual void MaterialInstance_SaveShaderStableKeysInner(UMaterialInstance&, const ITargetPlatform*, const FStableShaderKeyAndValue&) override
	{
		checkf(false, TEXT("MaterialInstance_SaveShaderStableKeysInner requires a registered IMaterialCookHost"));
	}
	virtual void MaterialInstance_AppendCompileStateDebugInfo(const UMaterialInstance&, FStringBuilderBase&) override {}
} GDefaultMaterialCookHost;

static IMaterialCookHost* GMaterialCookHost = &GDefaultMaterialCookHost;

void SetMaterialCookHost(IMaterialCookHost* Host)
{
	GMaterialCookHost = Host ? Host : &GDefaultMaterialCookHost;
}

IMaterialCookHost& GetMaterialCookHost()
{
	return *GMaterialCookHost;
}

static struct FDefaultMaterialCompileHost final : IMaterialCompileHost
{
	virtual void AddShaderMapIDsWithUnfinishedCompilation(FMaterial&, TArray<int32>&) override {}
	virtual bool IsCompilationFinished(const FMaterial&) override { return true; }
	virtual void CancelSupersededPendingCache(FMaterial&) override {}
	virtual void CancelCompilation(FMaterial&) override {}
	virtual void FinishCompilation(FMaterial&) override {}
	virtual void FinishCompilationBatch(const TCHAR*, const TArray<FMaterial*>&) override {}
	virtual void SetCompilingShaderMap(FMaterial&, FMaterialShaderMap*) override {}
	virtual bool ReleaseGameThreadCompilingShaderMap(FMaterial&) override { return false; }
	virtual bool TryMakeCookedShaderMapCompilable(FMaterial&, FString&) override { return false; }
	virtual void SetupMaterialEnvironment(const FMaterial&, TConstArrayView<FShaderParametersMetadata*>, const FMaterialUniformView&, FShaderCompilerEnvironment&) override {}
	virtual FString GetUniqueAssetName(const FMaterial&, const FMaterialShaderMapId&) override { return FString(); }
	virtual void BeginCacheShaders(FMaterial&, const FMaterialShaderMapId&, EMaterialShaderPrecompileMode, const ITargetPlatform*, TUniqueFunction<void(bool bSuccess)>&& CompletionCallback) override
	{
		if (CompletionCallback)
		{
			CompletionCallback(false);
		}
	}
	virtual bool ValidateCacheAttempt(const FMaterial&) override { return true; }
	virtual bool FinishCacheShaders(const FMaterial&) override { return false; }
	virtual void CacheGivenTypes(FMaterial&, const TArray<const FVertexFactoryType*>&, const TArray<const FShaderPipelineType*>&, const TArray<const FShaderType*>&) override {}
	virtual bool BeginCompileShaderMap(FMaterial&, const FMaterialShaderMapId&, const FStaticParameterSet&, EMaterialShaderPrecompileMode, const ITargetPlatform*) override { return false; }
	virtual void SubmitCompileJobs_GameThread(FMaterial&, EShaderCompileJobPriority) override {}
	virtual void SubmitCompileJobs_RenderThread(const FMaterial&, EShaderCompileJobPriority) override {}
	virtual uint64 GetReferencedTexturesHash(const FMaterial&) override { return 0; }
	virtual uint64 GetExpressionIncludesHash(const FMaterial&) override { return 0; }
	virtual uint64 GetExternalCodeReferencesHash(const FMaterialCachedExpressionData&) override { return 0; }
	virtual void UpdateEditorLoadedMaterialResources(EShaderPlatform) override {}
	virtual void PrepareDestroy_GameThread(FMaterial&) override {}
	virtual void AppendCompileStateDebugInfo(const FMaterial&, FStringBuilderBase&) override {}
	virtual void SubmitOnDemandCompileJobs(const FMaterial&, TArray<TRefCountPtr<FShaderCommonCompileJob>>&, const FMaterialShaderMap&) override {}
	virtual bool IsShaderCompilationSkipped() override { return true; }
	virtual FMaterialShaderMap* FindCompilingShaderMap(uint32) override { return nullptr; }
	virtual void CheckReleaseShaderMapCompilingId(FMaterialShaderMap&) override {}
	virtual bool IsDeserializingMaterialShaderMapOnCompletion() override { return false; }
	virtual FRWLock* GetDeserializingMaterialShaderMapsLock() override { return nullptr; }
	virtual void BeginCompileMaterialShader(const FMaterialShaderType&, EShaderCompileJobPriority, uint32, int32, const FMaterial*, const FMaterialCompilationOutput&, FSharedShaderCompilerEnvironment*, EShaderPlatform, EShaderPermutationFlags, TArray<TRefCountPtr<FShaderCommonCompileJob>>&, const FString&, const TCHAR*, const TCHAR*) override {}
	virtual void BeginCompileMaterialShaderPipeline(EShaderCompileJobPriority, uint32, EShaderPlatform, EShaderPermutationFlags, const FMaterial*, const FMaterialCompilationOutput&, FSharedShaderCompilerEnvironment*, const FShaderPipelineType*, TArray<TRefCountPtr<FShaderCommonCompileJob>>&, const FString&, const TCHAR*, const TCHAR*) override {}
	virtual void BeginCompileMeshMaterialShader(const FMeshMaterialShaderType&, EShaderCompileJobPriority, uint32, int32, EShaderPlatform, EShaderPermutationFlags, const FMaterial*, const FMaterialCompilationOutput&, FSharedShaderCompilerEnvironment*, const FVertexFactoryType*, TArray<TRefCountPtr<FShaderCommonCompileJob>>&, const FString&, const TCHAR*, const TCHAR*) override {}
	virtual void BeginCompileMeshMaterialShaderPipeline(EShaderCompileJobPriority, uint32, int32, EShaderPlatform, EShaderPermutationFlags, const FMaterial*, const FMaterialCompilationOutput&, FSharedShaderCompilerEnvironment*, const FVertexFactoryType*, const FShaderPipelineType*, TArray<TRefCountPtr<FShaderCommonCompileJob>>&, const FString&, const TCHAR*, const TCHAR*) override {}
} GDefaultMaterialCompileHost;

static IMaterialCompileHost* GMaterialCompileHost = &GDefaultMaterialCompileHost;

void SetMaterialCompileHost(IMaterialCompileHost* Host)
{
	GMaterialCompileHost = Host ? Host : &GDefaultMaterialCompileHost;
}

IMaterialCompileHost& GetMaterialCompileHost()
{
	return *GMaterialCompileHost;
}
#endif // WITH_EDITOR

} // namespace UE::Materials
