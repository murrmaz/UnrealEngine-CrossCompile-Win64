// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreTypes.h"
#include "Math/Color.h"
#include "Math/Vector2D.h"
#include "RenderResource.h"
#include "RHIDefinitions.h"
#include "Async/Mutex.h"
#include "Tasks/Task.h"
#include "Engine/BlendableInterface.h"
#include "Materials/MaterialProfileType.h"
#include "VirtualTexturingFwd.h"

#include <atomic>

#define UE_API RENDERASSETS_API

enum class EMaterialParameterType : uint8;

class FMaterial;
class FMaterialRenderProxy;
class FMaterialShaderMap;
class FMaterialUniformView;
class FMaterialVirtualTextureStack;
class FRHIComputeCommandList;
class FUniformExpressionCacheAsyncUpdater;
class FUniformExpressionSet;
class IAllocatedVirtualTexture;
class UMaterialInterface;
class URuntimeVirtualTexture;
class USparseVolumeTexture;
class UToonProfile;
class UTexture;
class UTextureCollection;
class UMaterialParameterCollection;

struct FAllocatedVTDescription;
struct FMaterialParameterValue;
struct FMaterialRenderContext;

struct FMemoryImageMaterialParameterInfo;
union FVirtualTextureProducerHandle;
using FHashedMaterialParameterInfo = FMemoryImageMaterialParameterInfo;

namespace UE::Shader
{
	struct FValue;
}

/**
 * Cached uniform expression values.
 */
struct FUniformExpressionCache
{
	/** Material uniform buffer. */
	FUniformBufferRHIRef UniformBuffer;
	/** Material uniform buffer used only by VS */
	FUniformBufferRHIRef UniformBufferVS;
	/** Allocated virtual textures, one for each entry in FUniformExpressionSet::VTStacks */
	TArray<IAllocatedVirtualTexture*> AllocatedVTs;
	/** Allocated virtual textures that will need destroying during a call to ResetAllocatedVTs() */
	TArray<IAllocatedVirtualTexture*> OwnedAllocatedVTs;
	/** Fallback uniform values for the entries of AllocatedVTs that are null because allocation is deferred to a safe point in the frame. */
	TArray<FVTAllocationFallback> VTAllocationFallbacks;
	/** Packed handles of the virtual texture producers this cache has destroyed callbacks registered for. */
	TArray<uint32> WatchedVirtualTextureProducers;
	/** Ids of parameter collections needed for rendering. */
	TArray<FGuid> ParameterCollections;
	/** Shader map that was used to cache uniform expressions on this material. This is used for debugging, verifying correct behavior and checking if the cache is up to date. */
	const FMaterialShaderMap* CachedUniformExpressionShaderMap = nullptr;

	/** Defined where FVTAllocationFallback is complete, this header only has its forward declaration. */
	UE_API FUniformExpressionCache();

	/** Destructor. */
	UE_API ~FUniformExpressionCache();

	void ResetAllocatedVTs();
};

struct FUniformExpressionCacheContainer
{
	inline FUniformExpressionCache& operator[](int32 Index)
	{
#if WITH_EDITOR
		return Elements[Index];
#else
#if WITH_RUNTIME_FEATURE_LEVEL_SWITCH
		return Elements[Index];
#else
		return Elements;
#endif
#endif
	}
private:
	// The editor and RFLS clients support multiple feature levels and need separate caches.
#if WITH_EDITOR
	FUniformExpressionCache Elements[ERHIFeatureLevel::Num];
#else
#if WITH_RUNTIME_FEATURE_LEVEL_SWITCH
	FUniformExpressionCache Elements[ERHIFeatureLevel::Num];
#else
	FUniformExpressionCache Elements;
#endif
#endif
};

/** Defines a scope to update deferred uniform expression caches using an async task to fill uniform buffers. If expression
 *  caches are updated within the scope, an async task may be launched. Otherwise the update is synchronous.
 */
class FUniformExpressionCacheAsyncUpdateScope
{
public:
	UE_API FUniformExpressionCacheAsyncUpdateScope();
	UE_API ~FUniformExpressionCacheAsyncUpdateScope();

	/** Call if a wait is required within the scope. */
	static UE_API void WaitForTask();
};

/**
 * A material render proxy used by the renderer.
 */
class FMaterialRenderProxy : public FRenderResource, public FNoncopyable
{
public:

	/** Cached uniform expressions. */
	mutable FUniformExpressionCacheContainer UniformExpressionCache;

	/** Default constructor. */
	UE_API FMaterialRenderProxy(FString InMaterialName);

	/** Destructor. */
	UE_API virtual ~FMaterialRenderProxy();

	/**
	 * Evaluates uniform expressions and stores them in OutUniformExpressionCache.
	 * @param OutUniformExpressionCache - The uniform expression cache to build.
	 * @param MaterialRenderContext - The context for which to cache expressions.
	 */
	UE_API void EvaluateUniformExpressions(FRHICommandListBase& RHICmdList, FUniformExpressionCache& OutUniformExpressionCache, const FMaterialRenderContext& Context, FUniformExpressionCacheAsyncUpdater* Updater = nullptr) const;

	/**
	 * Caches uniform expressions for efficient runtime evaluation.
	 * MaterialUpdateID - render tracing ID of the material update which caused this, or 0.
	 */
	UE_API void CacheUniformExpressions(FRHICommandListBase& RHICmdList, bool bRecreateUniformBuffer, uint64 MaterialUpdateID = 0);

	/** Cancels an in-flight cache operation. */
	UE_API void CancelCacheUniformExpressions();

	/**
	 * Enqueues a rendering command to cache uniform expressions for efficient runtime evaluation.
	 * bRecreateUniformBuffer - whether to recreate the material uniform buffer.
	 *		This is required if the FMaterial is being recompiled (the uniform buffer layout will change).
	 *		This should only be done if the calling code is using FMaterialUpdateContext to recreate the rendering state of primitives using this material, since cached mesh commands also cache uniform buffer pointers.
	 */
	UE_API void CacheUniformExpressions_GameThread(bool bRecreateUniformBuffer);

	/**
	 * Invalidates the uniform expression cache.
	 * MaterialUpdateID - render tracing ID of the material update which caused this, or 0.
	 */
	UE_API void InvalidateUniformExpressionCache(bool bRecreateUniformBuffer, uint64 MaterialUpdateID = 0);

	UE_API void UpdateUniformExpressionCacheIfNeeded(ERHIFeatureLevel::Type InFeatureLevel) const;
	UE_API const FMaterial* UpdateUniformExpressionCacheIfNeeded(FRHICommandListBase& RHICmdList, ERHIFeatureLevel::Type InFeatureLevel) const;

	/** Returns the FMaterial, without using a fallback if the FMaterial doesn't have a valid shader map. Can return NULL. */
	virtual const FMaterial* GetMaterialNoFallback(ERHIFeatureLevel::Type InFeatureLevel) const = 0;
	/** True while a rendering-thread shader map may still arrive for this feature level, so a pending uniform expression cache request keeps waiting. False once no FMaterial exists or its shader map assignment completed with no map. The default always waits. */
	virtual bool IsAwaitingRenderingThreadShaderMap(ERHIFeatureLevel::Type InFeatureLevel) const { return true; }
	virtual const FMaterialRenderProxy* GetFallback(ERHIFeatureLevel::Type InFeatureLevel) const = 0;

	// These functions should only be called by the rendering thread.

	/**
	 * Finds the FMaterial to use for rendering this FMaterialRenderProxy.  Will fall back to a default material if needed due to a content error, or async compilation.
	 * The returned FMaterial is guaranteed to have a complete shader map, so all relevant shaders should be available
	 * OutFallbackMaterialRenderProxy - The proxy that corresponds to the returned FMaterial, should be used for further rendering.  May be a fallback material, or 'this' if no fallback was needed
	 */
	UE_API const FMaterial& GetMaterialWithFallback(ERHIFeatureLevel::Type InFeatureLevel, const FMaterialRenderProxy*& OutFallbackMaterialRenderProxy) const;

	/**
	 * Finds the FMaterial to use for rendering this FMaterialRenderProxy.  Will fall back to a default material if needed due to a content error, or async compilation.
	 * Will always return a valid FMaterial, but unlike GetMaterialWithFallback, FMaterial's shader map may be incomplete
	 */
	UE_API const FMaterial& GetIncompleteMaterialWithFallback(ERHIFeatureLevel::Type InFeatureLevel) const;

	virtual UMaterialInterface* GetMaterialInterface() const { return NULL; }

	UE_API bool GetVectorValue(const FHashedMaterialParameterInfo& ParameterInfo, FLinearColor* OutValue, const FMaterialRenderContext& Context) const;
	UE_API bool GetScalarValue(const FHashedMaterialParameterInfo& ParameterInfo, float* OutValue, const FMaterialRenderContext& Context) const;
	UE_API bool GetTextureValue(const FHashedMaterialParameterInfo& ParameterInfo, const UTexture** OutValue, const FMaterialRenderContext& Context) const;
	UE_API bool GetTextureValue(const FHashedMaterialParameterInfo& ParameterInfo, const URuntimeVirtualTexture** OutValue, const FMaterialRenderContext& Context) const;
	UE_API bool GetTextureValue(const FHashedMaterialParameterInfo& ParameterInfo, const USparseVolumeTexture** OutValue, const FMaterialRenderContext& Context) const;
	UE_API bool GetTextureCollectionValue(const FHashedMaterialParameterInfo& ParameterInfo, const UTextureCollection** OutValue, const FMaterialRenderContext& Context) const;
	UE_API bool GetParameterCollectionValue(const FHashedMaterialParameterInfo& ParameterInfo, const UMaterialParameterCollection** OutValue, const FMaterialRenderContext& Context) const;
	UE_API bool GetParameterShaderValue(EMaterialParameterType Type, const FHashedMaterialParameterInfo& ParameterInfo, UE::Shader::FValue& OutValue, const FMaterialRenderContext& Context) const;
	virtual bool GetParameterValue(EMaterialParameterType Type, const FHashedMaterialParameterInfo& ParameterInfo, FMaterialParameterValue& OutValue, const FMaterialRenderContext& Context) const = 0;
	virtual bool GetUserSceneTextureOverride(FName& InOutValue) const { return false; }
	UE_API FName GetUserSceneTextureOutput(const FMaterial* Base) const;
	UE_API virtual EBlendableLocation GetBlendableLocation(const FMaterial* Base) const;
	UE_API virtual int32 GetBlendablePriority(const FMaterial* Base) const;


	bool IsDeleted() const
	{
		return DeletedFlag != 0;
	}

	void MarkForGarbageCollection()
	{
		MarkedForGarbageCollection = -1;
	}

	bool IsMarkedForGarbageCollection() const
	{
		return MarkedForGarbageCollection != 0;
	}

	void MarkTransient()
	{
		bMarkedTransient = 1;
	}

	// FRenderResource interface.
	UE_API virtual void InitRHI(FRHICommandListBase& RHICmdList) override;
	UE_API virtual void ReleaseRHI() override;
	UE_API virtual void ReleaseResource() override;

#if WITH_EDITOR
	static const TSet<FMaterialRenderProxy*>& GetMaterialRenderProxyMap()
	{
		check(!FPlatformProperties::RequiresCookedData());
		return MaterialRenderProxyMap;
	}

	static FCriticalSection& GetMaterialRenderProxyMapLock()
	{
		return MaterialRenderProxyMapLock;
	}
#endif

	// Subsurface profile
	// When Substrate is enabled, this is ONLY used as an override for Subsurface Profile on material instance (override all Subsurface Profiles at once for now)
	void SetSubsurfaceProfileRT(const UE::Materials::FMaterialProfileRef& Ref) { SubsurfaceProfileRT = Ref; }
	UE::Materials::FMaterialProfileRef GetSubsurfaceProfileRT() const { return SubsurfaceProfileRT; }

	// Subsurface profiles
	void ClearSubsurfaceProfileRT() { SubsurfaceProfilesRT.Empty(); SubsurfaceProfilesParameterNamesRT.Empty(); }
	// ParameterName MUST come from SubsurfaceProfile::CreateSubsurfaceProfileParameterName so it matches the name the
	// material translator baked into the uniform expression set. Cached at proxy-update time because rebuilding it per
	// lookup costs two FString allocations plus a name-table hash, on the uniform expression update path.
	void AddSubsurfaceProfileRT(const UE::Materials::FMaterialProfileRef& Ref, const FName& ParameterName) { SubsurfaceProfilesRT.Add(Ref); SubsurfaceProfilesParameterNamesRT.Add(ParameterName); }
	UE::Materials::FMaterialProfileRef GetSubsurfaceProfileRT(uint32 Index) const { check(Index<uint32(SubsurfaceProfilesRT.Num())); return SubsurfaceProfilesRT[Index]; }
	const FName& GetSubsurfaceProfileParameterNameRT(uint32 Index) const { check(Index<uint32(SubsurfaceProfilesParameterNamesRT.Num())); return SubsurfaceProfilesParameterNamesRT[Index]; }
	const uint32 NumSubsurfaceProfileRT() const { return SubsurfaceProfilesRT.Num(); }

	// Specular profiles
	void ClearSpecularProfileRT() { SpecularProfilesRT.Empty(); SpecularProfilesParameterNamesRT.Empty(); }
	void AddSpecularProfileRT(const UE::Materials::FMaterialProfileRef& Ref, const FName& ParameterName = NAME_None) { SpecularProfilesRT.Add(Ref); SpecularProfilesParameterNamesRT.Add(ParameterName); }
	UE::Materials::FMaterialProfileRef GetSpecularProfileRT(uint32 Index) const { check(Index<uint32(SpecularProfilesRT.Num())); return SpecularProfilesRT[Index]; }
	const FName& GetSpecularProfileParameterNameRT(uint32 Index) const { check(Index<uint32(SpecularProfilesParameterNamesRT.Num())); return SpecularProfilesParameterNamesRT[Index]; }
	const uint32 NumSpecularProfileRT() const { return SpecularProfilesRT.Num(); }
	// Specular profiles override
	void SetSpecularProfileOverrideRT(const UE::Materials::FMaterialProfileRef& Ref) { SpecularProfileOverrideRT = Ref; }
	UE::Materials::FMaterialProfileRef GetSpecularProfileOverrideRT() const { return SpecularProfileOverrideRT; }

	// Toon profiles
	void ClearToonProfileRT() { ToonProfilesRT.Empty(); ToonProfilesParameterNamesRT.Empty(); }
	void AddToonProfileRT(const UE::Materials::FMaterialProfileRef& Ref, const FName& ParameterName) { ToonProfilesRT.Add(Ref); ToonProfilesParameterNamesRT.Add(ParameterName); }
	UE::Materials::FMaterialProfileRef GetToonProfileRT(uint32 Index) const { check(Index<uint32(ToonProfilesRT.Num())); return ToonProfilesRT[Index]; }
	const FName& GetToonProfileParameterNameRT(uint32 Index) const { check(Index<uint32(ToonProfilesParameterNamesRT.Num())); return ToonProfilesParameterNamesRT[Index]; }
	const uint32 NumToonProfileRT() const { return ToonProfilesRT.Num(); }
	UE_DEPRECATED(5.8, "Deprecated, using toon profile parameters instead of a single override on instance.")
	void  AddToonProfileRT(const UToonProfile* Ptr) {  }

	// Toon profiles override
	UE_DEPRECATED(5.8, "Deprecated, using toon profile parameters instead of a single override on instance.")
	void SetToonProfileOverrideRT(const UToonProfile* Ptr) {  }
	UE_DEPRECATED(5.8, "Deprecated, using toon profile parameters instead of a single override on instance.")
	const UToonProfile* GetToonProfileOverrideRT() const { return nullptr; }

	// Neural profiles
	void SetNeuralProfileRT(const UE::Materials::FMaterialProfileRef& Ref) { NeuralProfileRT = Ref; }
	UE::Materials::FMaterialProfileRef GetNeuralProfileRT() const { return NeuralProfileRT; }

	static UE_API void UpdateDeferredCachedUniformExpressions();
	static UE_API void UpdateDeferredCachedUniformExpressions(FRHICommandListBase& RHICmdList, UE::Tasks::FTask* TaskIfAsync = nullptr);

	static UE_API bool HasDeferredUniformExpressionCacheRequests();

	int32 GetExpressionCacheSerialNumber() const { return UniformExpressionCacheSerialNumber; }

#if WITH_EDITOR || WITH_ODSC
	 // Changes every time any proxy releases a cached uniform buffer. Used to provoke an update of the Nanite shading bins.
	static uint32 GetReleasedUniformBufferSerialNumber() { return ReleasedUniformBufferSerialNumber; }
#endif

	const FString& GetMaterialName() const { return MaterialName; }

protected:
	UE_API virtual void EvaluateParameterCollections(FRHICommandListBase& RHICmdList, FUniformExpressionCache& OutUniformExpressionCache, const FMaterialRenderContext& Context, FUniformExpressionCacheAsyncUpdater* Updater) const;

	/** Finds the subsurface or specular profile that a scalar parameter is named after, and returns the id of it or of its override. */
	bool GetProfileIdByParameterName(const FHashedMaterialParameterInfo& ParameterInfo, float& OutProfileId) const;

private:
	UE_API IAllocatedVirtualTexture* GetPreallocatedVTStack(const FMaterialRenderContext& Context, const FMaterialUniformView& Uniforms, const FMaterialVirtualTextureStack& VTStack, TArray<uint32>& InOutWatchedProducers) const;

	/** Fills the description a streaming virtual texture stack allocates with. Returns false if the stack has no valid layer. */
	bool GetVTStackDescription(FMaterialRenderContext const& InContext, FMaterialUniformView const& InUniforms, FMaterialVirtualTextureStack const& InVTStack, FAllocatedVTDescription& OutDescription) const;

	/** Registers destroyed callbacks for the producers watched by every feature level's cache, replacing the ones registered before. */
	void UpdateVirtualTextureCallbacks() const;
	void ReleaseVirtualTextureCallbacks() const;
	static void OnVirtualTextureDestroyedCB(const FVirtualTextureProducerHandle& ProducerHandle, void* Baton);

	/** Releases the allocated virtual textures and callbacks of every feature level's cache, so the next evaluation resolves every stack again. */
	void ReleaseVirtualTextureStacks();

	virtual void StartCacheUniformExpressions() const {}
	virtual void FinishCacheUniformExpressions() const {}

	// Drops a cached uniform buffer, bumping ReleasedUniformBufferSerialNumber.
	static UE_API void ReleaseCachedUniformBuffer(FUniformBufferRHIRef& UniformBuffer);

	UE::Materials::FMaterialProfileRef SubsurfaceProfileRT;	// Overrides all SubsurfaceProfilesRT when set, used when set from material instance to respect the legacy workflow
	TArray<UE::Materials::FMaterialProfileRef> SubsurfaceProfilesRT;
	TArray<FName> SubsurfaceProfilesParameterNamesRT;	// Parallel to SubsurfaceProfilesRT
	TArray<UE::Materials::FMaterialProfileRef> SpecularProfilesRT;
	TArray<FName> SpecularProfilesParameterNamesRT;	// Parallel to SpecularProfilesRT
	UE::Materials::FMaterialProfileRef SpecularProfileOverrideRT;
	UE::Materials::FMaterialProfileRef NeuralProfileRT;
	FString MaterialName;
	TArray<UE::Materials::FMaterialProfileRef> ToonProfilesRT;
	TArray<const FName> ToonProfilesParameterNamesRT;

	/** Incremented each time UniformExpressionCache is modified */
	mutable int32 UniformExpressionCacheSerialNumber = 0;

	/** For tracking down a bug accessing a deleted proxy. */
	mutable uint8 MarkedForGarbageCollection : 1;
	mutable uint8 DeletedFlag : 1;
	mutable uint8 ReleaseResourceFlag : 1;
	/** Set true if this is a transient, one frame object. */
	uint8 bMarkedTransient : 1;
	/** If any VT producer destroyed callbacks have been registered */
	mutable uint8 bHasVirtualTextureCallbacks : 1;
	mutable uint8 bHasMaterialCacheCallbacks : 1;

	/** Mutex for locking uniform expression invalidation / evaluation for this material. */
	mutable UE::FMutex Mutex;

#if WITH_EDITOR
	/**
	 * Tracks all material render proxies in all scenes.
	 * This is used to propagate new shader maps to materials being used for rendering.
	 */
	static UE_API TSet<FMaterialRenderProxy*> MaterialRenderProxyMap;

	/**
	 * Lock that guards the access to the render proxy map
	 */
	static UE_API FCriticalSection MaterialRenderProxyMapLock;
#endif

#if WITH_EDITOR || WITH_ODSC
	static UE_API std::atomic<uint32> ReleasedUniformBufferSerialNumber;
#endif

	static UE_API TSet<FMaterialRenderProxy*> DeferredUniformExpressionCacheRequests;
	static UE_API UE::FMutex DeferredUniformExpressionCacheRequestsMutex;
};

/**
 * An material render proxy which overrides the material's Color vector parameter.
 */
class FColoredMaterialRenderProxy : public FMaterialRenderProxy
{
public:
	const FMaterialRenderProxy* const Parent;
	const FLinearColor Color;
	FName ColorParamName;

	/** Initialization constructor. */
	UE_API FColoredMaterialRenderProxy(const FMaterialRenderProxy* InParent, const FLinearColor& InColor, FName InColorParamName = NAME_Color);

	// FMaterialRenderProxy interface.
	UE_API virtual const FMaterial* GetMaterialNoFallback(ERHIFeatureLevel::Type InFeatureLevel) const override;
	UE_API virtual bool IsAwaitingRenderingThreadShaderMap(ERHIFeatureLevel::Type InFeatureLevel) const override;
	UE_API virtual const FMaterialRenderProxy* GetFallback(ERHIFeatureLevel::Type InFeatureLevel) const override;
	UE_API virtual bool GetParameterValue(EMaterialParameterType Type, const FHashedMaterialParameterInfo& ParameterInfo, FMaterialParameterValue& OutValue, const FMaterialRenderContext& Context) const override;
};

/**
 * An material render proxy which overrides the material's Color vector and Texture parameter (mixed together).
 */
class FColoredTexturedMaterialRenderProxy : public FColoredMaterialRenderProxy
{
public:
	const UTexture* Texture;
	FName TextureParamName;
	float UVChannel = 0;
	FName UVChannelParamName = FName("None");

	/** Initialization constructor. */
	UE_API FColoredTexturedMaterialRenderProxy(const FMaterialRenderProxy* InParent, const FLinearColor& InColor, FName InColorParamName, const UTexture* InTexture, FName InTextureParamName);

	UE_API virtual bool GetParameterValue(EMaterialParameterType Type, const FHashedMaterialParameterInfo& ParameterInfo, FMaterialParameterValue& OutValue, const FMaterialRenderContext& Context) const override;
};

/**
 * A material render proxy which overrides the selection color
 */
class FOverrideSelectionColorMaterialRenderProxy : public FMaterialRenderProxy
{
public:
	const FMaterialRenderProxy* const Parent;
	const FLinearColor SelectionColor;

	/** Initialization constructor. */
	UE_API FOverrideSelectionColorMaterialRenderProxy(const FMaterialRenderProxy* InParent, const FLinearColor& InSelectionColor);

	// FMaterialRenderProxy interface.
	UE_API virtual const FMaterial* GetMaterialNoFallback(ERHIFeatureLevel::Type InFeatureLevel) const override;
	UE_API virtual bool IsAwaitingRenderingThreadShaderMap(ERHIFeatureLevel::Type InFeatureLevel) const override;
	UE_API virtual const FMaterialRenderProxy* GetFallback(ERHIFeatureLevel::Type InFeatureLevel) const override;
	UE_API virtual bool GetParameterValue(EMaterialParameterType Type, const FHashedMaterialParameterInfo& ParameterInfo, FMaterialParameterValue& OutValue, const FMaterialRenderContext& Context) const override;
};

/**
 * An material render proxy which overrides the material's Color and Lightmap resolution vector parameter.
 */
class FLightingDensityMaterialRenderProxy : public FColoredMaterialRenderProxy
{
public:
	const FVector2D LightmapResolution;

	/** Initialization constructor. */
	UE_API FLightingDensityMaterialRenderProxy(const FMaterialRenderProxy* InParent, const FLinearColor& InColor, const FVector2D& InLightmapResolution);

	// FMaterialRenderProxy interface.
	UE_API virtual bool GetParameterValue(EMaterialParameterType Type, const FHashedMaterialParameterInfo& ParameterInfo, FMaterialParameterValue& OutValue, const FMaterialRenderContext& Context) const override;
};

#undef UE_API
