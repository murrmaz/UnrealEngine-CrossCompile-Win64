// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Async/TaskGraphFwd.h"
#include "Containers/Array.h"
#include "Containers/ArrayView.h"
#include "CoreTypes.h"
#include "Math/IntVector.h"
#include "Math/Vector4.h"
#include "Misc/Guid.h"
#include "PSOPrecacheFwd.h"
#include "RHIDefinitions.h"
#include "RHIFeatureLevel.h"
#include "RHIShaderPlatform.h"
#include "VirtualTexturingFwd.h"

#define UE_API RENDERASSETS_API

class FMaterial;
class FMaterialRenderProxy;
class FMaterialShaderMap;
class FMaterialShaderMapId;
class FRHICommandListBase;
class FRHISamplerState;
class FRHIShaderResourceView;
class FRHITexture;
class FString;
class FVirtualTexture2DResource;
class IAllocatedVirtualTexture;
class UMaterialCacheField;
class UMaterialInstance;
class UMaterialInterface;
class UObject;
class UTexture;

namespace UE::MaterialInstance
{
	struct FRenderProxyDependencyContext;
}

namespace UE::Materials
{

struct FMaterialCacheTagBindingView
{
	FRHIShaderResourceView* TagBufferSRV = nullptr;
	FRHITexture* PageTableSRV = nullptr;
	TArray<FRHIShaderResourceView*, TInlineAllocator<VIRTUALTEXTURE_SPACE_MAXLAYERS>> PhysicalTextureSRVs;
};

/**
 * What the Material runtime needs from the layers above RenderAssets (Engine).
 * Registered by Engine at startup via SetMaterialHost().
 * A process without Engine uses a safe no-op default host.
 */
class IMaterialHost
{
public:
	// 1. Engine-owned Render Assets (SVT, VT2D, TextureCollection, MPC, MaterialCache)
	virtual void GetVirtualTexture2DLayout(const FVirtualTexture2DResource& Resource, FVirtualTextureProducerHandle& OutProducer, uint32& OutTileSize, uint32& OutBorderSize, bool& OutSRGB, FRHISamplerState*& OutSampler) = 0;

	virtual FUintVector4 GetMaterialCacheTagUniformData(const FGuid& TagGuid) = 0;
	virtual FMaterialCacheTagBindingView GetMaterialCacheTagBindingData(const FGuid& TagGuid) = 0;
	virtual void GetMaterialCacheFieldUniformData(const UMaterialCacheField* Field, FUintVector4 (&OutPackedEntry)[8]) = 0;
	virtual void AddMaterialCacheTagInvalidationCallback(const FGuid& TagGuid, void (*Callback)(void*), void* Baton) = 0;
	virtual void AddMaterialCacheFieldInvalidationCallback(void (*Callback)(void*), void* Baton) = 0;
	virtual void RemoveMaterialCacheInvalidationCallbacks(void* Baton) = 0;
	/** Reserves a primitive tag offset for a material cache field, MATERIAL_CACHE_FIELD_INVALID_TAG without a renderer. May be called from any thread. */
	virtual uint32 AllocateMaterialCachePrimitiveTagOffset() = 0;
	/** Releases an offset AllocateMaterialCachePrimitiveTagOffset returned. May be called from any thread. */
	virtual void FreeMaterialCachePrimitiveTagOffset(uint32 TagOffset) = 0;

	// 2. Engine Runtime State & Scene/Component Integration
	/** Every material render state is stale, e.g. after a global material setting changed. */
	virtual void OnAllMaterialRenderStateInvalidated() = 0;

	// 2b. Optional Renderer Integration (safe no-op when Renderer is absent)
	virtual IAllocatedVirtualTexture* AllocateVirtualTexture(FRHICommandListBase& RHICmdList, const FAllocatedVTDescription& Desc) = 0;
	virtual IAllocatedVirtualTexture* TryAllocateVirtualTexture(FRHICommandListBase& InRHICmdList, FAllocatedVTDescription const& InDesc, FVTAllocationFallback& OutFallback) = 0;
	virtual void DestroyVirtualTexture(IAllocatedVirtualTexture* AllocatedVT) = 0;
	virtual void AddVirtualTextureProducerDestroyedCallback(const FVirtualTextureProducerHandle& Handle, FVTProducerDestroyedFunction* Function, void* Baton) = 0;
	virtual uint32 RemoveAllVirtualTextureProducerDestroyedCallbacks(const void* Baton) = 0;
	virtual void AddVirtualTextureDeferredAllocationCallback(FVTDeferredAllocationFunction* InFunction, void* InBaton) = 0;
	virtual void InvalidatePathTracedOutputForMaterialParameter() = 0;
	virtual void NotifyMaterialFallbackProxiesMaterialized(TConstArrayView<const UMaterialInterface*> Instances, bool bInvalidateDependents) = 0;

	// 2c. Fallback Render Proxy Dependents (rare fallback path only)
	virtual void RegisterFallbackProxyDependent(const UE::MaterialInstance::FRenderProxyDependencyContext& Context, const UMaterialInstance& Instance) = 0;
	virtual void FlushFallbackProxyDependents(UMaterialInstance& Instance) = 0;
	virtual void PurgeFallbackProxyDependents(const UMaterialInstance& Instance) = 0;
	// Marks a dependent queued with QueueFallbackProxyDependentDirty, at the frame-start drain.
	virtual void MarkFallbackProxyDependentDirty(UObject& Dependent) = 0;

	// 2d. Render Tracing (coarse shader-map apply batch)
	virtual uint64 GetActiveMaterialUpdateTraceID() = 0;
	virtual void TraceMaterialUpdateShaderMapsApplied(uint64 MaterialUpdateID, int32 NumMaterials, TConstArrayView<bool> UpdatedFeatureLevels) = 0;
	virtual void TraceMaterialUpdateMaterial(uint64 MaterialUpdateID, const FMaterial& Material) = 0;

	// 4. PSO Precaching, ODSC & Shader Stats
	virtual void PrecachePostLoadPSOs(UMaterialInterface& Material) = 0;
	virtual void PrecacheFallbackMaterialPSOs(UMaterialInterface* Material) = 0;
	virtual FMaterialPSOPrecacheRequestID PrecacheMaterialPSOs(ERHIFeatureLevel::Type FeatureLevel, FMaterial* Material, const FPSOPrecacheVertexFactoryData& VertexFactoryData, const FPSOPrecacheParams& PrecachePSOParams, EPSOPrecachePriority Priority, FGraphEventArray& GraphEvents) = 0;
	virtual void ReleasePSOPrecacheData(TConstArrayView<FMaterialPSOPrecacheRequestID> RequestIDs) = 0;
#if WITH_ODSC
	virtual bool IsODSCActive() = 0;
	virtual FMaterialShaderMap* FindODSCMaterialShaderMap(const FString& MaterialName, const FMaterialShaderMapId& ShaderMapId) = 0;
	virtual void RegisterODSCMaterialShaderMaps(const FString& MaterialName, TConstArrayView<FMaterialShaderMap*> ShaderMaps) = 0;
	virtual void UnregisterODSCMaterialName(const FMaterial* Material) = 0;
	virtual void RegisterODSCMaterialInstance(const UMaterialInstance* Instance) = 0;
	virtual void UnregisterODSCMaterialInstance(const UMaterialInstance* Instance) = 0;
#endif

#if WITH_EDITOR
	// 6. Editor Runtime Notifications & Misc
	/** The render proxy's material changed, so anything baked from it is stale. */
	virtual void OnMaterialRenderProxyInvalidated(FMaterialRenderProxy* Proxy) = 0;
	/** True while a game session runs in this process next to the editor. */
	virtual bool IsInProcessGameSessionActive() = 0;
#endif

protected:
	~IMaterialHost() = default;
};

/** Sets the Material host of the process. Must outlive material usage. */
UE_API void SetMaterialHost(IMaterialHost* Host);
UE_API IMaterialHost& GetMaterialHost();

} // namespace UE::Materials

#undef UE_API
