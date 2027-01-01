// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Materials/MaterialRenderProxy.h"

#include "Engine/Texture.h"
#include "Engine/TextureCollection.h"
#include "ExternalTexture.h"
#include "MaterialCachedData.h"
#include "MaterialDomain.h"
#include "MaterialShared.h"
#include "Materials/IMaterialHost.h"
#include "Materials/Material.h"
#include "Materials/MaterialProxyTracing.h"
#include "Materials/MaterialUniformBuffer.h"
#include "Misc/MemStack.h"
#include "ProfilingDebugging/CountersTrace.h"
#include "RenderCore.h"
#include "RenderGraphBuilder.h"
#include "RenderingThread.h"
#include "RenderUtils.h"
#include "Shader/Preshader2.h"
#include "Shader/ShaderTypes.h"
#include "Textures/TextureResource.h"
#include "VirtualTexturing.h"
#include "VT/RuntimeVirtualTexture.h"

int32 GDeferUniformExpressionCaching = 1;
FAutoConsoleVariableRef CVarDeferUniformExpressionCaching(
	TEXT("r.DeferUniformExpressionCaching"),
	GDeferUniformExpressionCaching,
	TEXT("Whether to defer caching of uniform expressions until a rendering command needs them up to date.  Deferring updates is more efficient because multiple SetVectorParameterValue calls in a frame will only result in one update."),
	ECVF_RenderThreadSafe
);

int32 GUniformExpressionCacheAsyncUpdates = 1;
FAutoConsoleVariableRef CVarUniformExpressionCacheAsyncUpdates(
	TEXT("r.UniformExpressionCacheAsyncUpdates"),
	GUniformExpressionCacheAsyncUpdates,
	TEXT("Whether to allow async updates of uniform expression caches."),
	ECVF_RenderThreadSafe);

// Running totals. Uniform expressions are evaluated on several threads, so they are counted here and emitted from the render thread,
// which keeps the traced values in order.
TRACE_DECLARE_INT_COUNTER(VTMaterialStacksKept, TEXT("VirtualTexturing/Materials/StacksKept"));
TRACE_DECLARE_INT_COUNTER(VTMaterialStacksAllocated, TEXT("VirtualTexturing/Materials/StacksAllocated"));
#if COUNTERSTRACE_ENABLED
static std::atomic<int64> GNumVTStacksKept = 0;
static std::atomic<int64> GNumVTStacksAllocated = 0;
#endif

int32 GForceRefreshTextureStacksOnMaterialRecache = 0;
FAutoConsoleVariableRef CVarVTForceRefreshOnMaterialRecache(
	TEXT("r.VT.ForceRefreshOnMaterialRecache"),
	GForceRefreshTextureStacksOnMaterialRecache,
	TEXT("When on, every stack is released on material invalidation and allocated again on the next evaluation."),
	ECVF_RenderThreadSafe);

FUniformExpressionCache::FUniformExpressionCache() = default;

FUniformExpressionCache::~FUniformExpressionCache()
{
	ResetAllocatedVTs();
	UniformBuffer.SafeRelease();
	UniformBufferVS.SafeRelease();
}

class FUniformExpressionCacheAsyncUpdateTask
{
public:
	void Begin()
	{
		ReferenceCount++;
	}

	void End()
	{
		check(ReferenceCount > 0);
		if (--ReferenceCount == 0)
		{
			Wait();
			Task = {};
		}
	}

	bool IsEnabled() const
	{
		return ReferenceCount > 0 && GUniformExpressionCacheAsyncUpdates > 0 && !GRHICommandList.Bypass();
	}

	void SetTask(const UE::Tasks::FTask& InTask)
	{
		check(IsEnabled());
		Task = InTask;
	}

	const UE::Tasks::FTask& GetTask() { return Task; }

	void Wait()
	{
		Task.Wait();
	}

private:
	UE::Tasks::FTask Task;
	int32 ReferenceCount = 0;

} GUniformExpressionCacheAsyncUpdateTask;

FUniformExpressionCacheAsyncUpdateScope::FUniformExpressionCacheAsyncUpdateScope()
{
	ENQUEUE_RENDER_COMMAND(BeginAsyncUniformExpressionCacheUpdates)(
		[](FRHICommandList&)
		{
			GUniformExpressionCacheAsyncUpdateTask.Begin();
		});
}

FUniformExpressionCacheAsyncUpdateScope::~FUniformExpressionCacheAsyncUpdateScope()
{
	ENQUEUE_RENDER_COMMAND(EndAsyncUniformExpressionCacheUpdates)(
		[](FRHICommandList&)
		{
			GUniformExpressionCacheAsyncUpdateTask.End();
		});
}

void FUniformExpressionCacheAsyncUpdateScope::WaitForTask()
{
	GUniformExpressionCacheAsyncUpdateTask.Wait();
}

RENDERASSETS_API void FillMaterialUniformBuffer(const FMaterialRenderContext& Context, const FMaterialUniformTable& UniformTable, TConstArrayView<IAllocatedVirtualTexture*> AllocatedVTs, TConstArrayView<FVTAllocationFallback> InVTAllocationFallbacks, FMaterialUniformBuffer& Buffer);

// Uploads the buffer of the vertex stage too when LayoutVS is given. Allocates from the mem stack of the thread.
static void UpdateUniformBuffers(
	FRHICommandListBase& RHICmdList,
	const FMaterialRenderContext& Context,
	const FMaterialUniformTable& UniformTable,
	TConstArrayView<IAllocatedVirtualTexture*> AllocatedVTs,
	TConstArrayView<FVTAllocationFallback> InVTAllocationFallbacks,
	const FRHIUniformBufferLayout& Layout,
	const FRHIUniformBufferLayout* LayoutVS,
	FUniformBufferRHIRef& InOutUniformBuffer,
	FUniformBufferRHIRef& InOutUniformBufferVS)
{
	FMemStack& MemStack = FMemStack::Get();
	FMaterialUniformBuffer Buffer(MemStack, Layout, UniformTable.NumPrimitiveFloat4s, UniformTable.PreshaderData.Preshader2TemporarySize);

	check(Context.MaterialRenderProxy);
	FillMaterialUniformBuffer(Context, UniformTable, AllocatedVTs, InVTAllocationFallbacks, Buffer);

	Buffer.Upload(RHICmdList, InOutUniformBuffer);
	if (LayoutVS)
	{
		Buffer.UploadCompact(RHICmdList, MemStack, *LayoutVS, *UniformTable.GetCompactUniformsVS(), InOutUniformBufferVS);
	}
}

class FUniformExpressionCacheAsyncUpdater
{
public:
	void Add(FUniformExpressionCache* UniformExpressionCache, const FMaterialCompilationOutput* CompilationOutput, const FRHIUniformBufferLayout* UniformBufferLayout, const FRHIUniformBufferLayout* InUniformBufferLayoutVS, const FMaterialRenderContext& Context)
	{
		Items.Emplace(UniformExpressionCache, CompilationOutput, UniformBufferLayout, InUniformBufferLayoutVS, Context);
	}

	void Update(FRHICommandListBase& RHICmdList)
	{
		check(!RHICmdList.IsImmediate());

		if (Items.IsEmpty())
		{
			RHICmdList.FinishRecording();
			return;
		}

		UE::Tasks::FTask Task = UE::Tasks::Launch(
			UE_SOURCE_LOCATION,
			[Items = MoveTemp(Items), &RHICmdList]
			{
				TRACE_CPUPROFILER_EVENT_SCOPE(FUniformExpressionCacheAsyncUpdater::Update);
				FTaskTagScope Scope(ETaskTag::EParallelRenderingThread);

				{
					FRHICommandListScopedFence ScopedFence(RHICmdList);
					FMemMark Mark(FMemStack::Get());

					for (const FItem& Item : Items)
					{
						FMaterialRenderContext Context(Item.MaterialRenderProxy, *Item.Material, Item.bShowSelection);

						if (Item.UniformTable)
						{
							FUniformBufferRHIRef UniformBuffer = Item.UniformBuffer;
							FUniformBufferRHIRef UniformBufferVS = Item.UniformBufferVS;
							UpdateUniformBuffers(RHICmdList, Context, *Item.UniformTable, Item.AllocatedVTs, Item.VTAllocationFallbacks, *Item.UniformBufferLayout, UniformBufferVS ? Item.UniformBufferLayoutVS : nullptr, UniformBuffer, UniformBufferVS);
							continue;
						}

						uint32 TempBufferSize = Item.UniformBufferLayout->ConstantBufferSize + Item.UniformExpressionSet->GetTemporaryBufferSize() * (4 * sizeof(float));
						uint8* TempBuffer = FMemStack::Get().PushBytes(TempBufferSize, SHADER_PARAMETER_STRUCT_ALIGNMENT);

						Item.UniformExpressionSet->FillUniformBuffer(Context, Item.AllocatedVTs, Item.UniformBufferLayout, TempBuffer, TempBufferSize, Item.VTAllocationFallbacks);
				
						if (Item.UniformBufferVS)
						{
							check(Item.UniformBufferVS != Item.UniformBuffer);
							check(Item.UniformBufferLayoutVS);
							check(Item.UniformsVS);
							uint8* UniformsVSTempBuffer = FMemStack::Get().PushBytes(Item.UniformBufferLayoutVS->ConstantBufferSize, SHADER_PARAMETER_STRUCT_ALIGNMENT);
							FUniformExpressionSet::CompactUniformBuffer(UniformsVSTempBuffer, Item.UniformBufferLayoutVS->ConstantBufferSize, TempBuffer, Item.UniformBufferLayout->ConstantBufferSize, *Item.UniformsVS);
							RHICmdList.UpdateUniformBuffer(Item.UniformBufferVS, UniformsVSTempBuffer);
						}

						RHICmdList.UpdateUniformBuffer(Item.UniformBuffer, TempBuffer);
					}
				}

				RHICmdList.FinishRecording();

			}, GUniformExpressionCacheAsyncUpdateTask.GetTask());

		GUniformExpressionCacheAsyncUpdateTask.SetTask(Task);
	}

private:
	struct FItem
	{
		FItem() = default;
		FItem(FUniformExpressionCache* InUniformExpressionCache, const FMaterialCompilationOutput* InCompilationOutput, const FRHIUniformBufferLayout* InUniformBufferLayout, const FRHIUniformBufferLayout* InUniformBufferLayoutVS, const FMaterialRenderContext& Context)
			: UniformBuffer(InUniformExpressionCache->UniformBuffer)
			, UniformBufferVS(InUniformExpressionCache->UniformBufferVS)
			, AllocatedVTs(InUniformExpressionCache->AllocatedVTs)
			, VTAllocationFallbacks(InUniformExpressionCache->VTAllocationFallbacks)
			, UniformExpressionSet(&InCompilationOutput->UniformExpressionSet)
			, UniformTable(InCompilationOutput->UsesUniformTable() ? &InCompilationOutput->UniformTable : nullptr)
			, UniformBufferLayout(InUniformBufferLayout)
			, UniformBufferLayoutVS(InUniformBufferLayoutVS)
			, MaterialRenderProxy(Context.MaterialRenderProxy)
			, Material(&Context.Material)
			, UniformsVS(FMaterialUniformView(*InCompilationOutput).GetCompactUniformsVS())
			, bShowSelection(Context.bShowSelection)
		{
			check((UniformBufferVS == nullptr) || (UniformBufferVS != UniformBuffer));
		}

		TRefCountPtr<FRHIUniformBuffer> UniformBuffer;
		TRefCountPtr<FRHIUniformBuffer> UniformBufferVS;
		TArray<IAllocatedVirtualTexture*, FConcurrentLinearArrayAllocator> AllocatedVTs;
		TArray<FVTAllocationFallback, FConcurrentLinearArrayAllocator> VTAllocationFallbacks;
		const FUniformExpressionSet* UniformExpressionSet = nullptr;
		const FMaterialUniformTable* UniformTable = nullptr;
		const FRHIUniformBufferLayout* UniformBufferLayout = nullptr;
		const FRHIUniformBufferLayout* UniformBufferLayoutVS = nullptr;
		const FMaterialRenderProxy* MaterialRenderProxy = nullptr;
		const FMaterial* Material = nullptr;
		const FCompactUniformExpressionSet* UniformsVS = nullptr;
		bool bShowSelection = false;
	};

	TArray<FItem, FConcurrentLinearArrayAllocator> Items;
};

void FUniformExpressionCache::ResetAllocatedVTs()
{
	for (int32 i = 0; i < OwnedAllocatedVTs.Num(); ++i)
	{
		UE::Materials::GetMaterialHost().DestroyVirtualTexture(OwnedAllocatedVTs[i]);
	}
	AllocatedVTs.Reset();
	OwnedAllocatedVTs.Reset();
	VTAllocationFallbacks.Reset();
}


bool FMaterialRenderProxy::GetVectorValue(const FHashedMaterialParameterInfo& ParameterInfo, FLinearColor* OutValue, const FMaterialRenderContext& Context) const
{
	FMaterialParameterValue Value;
	if (GetParameterValue(EMaterialParameterType::Vector, ParameterInfo, Value, Context))
	{
		*OutValue = Value.AsLinearColor();
		return true;
	}
	return false;
}

bool FMaterialRenderProxy::GetScalarValue(const FHashedMaterialParameterInfo& ParameterInfo, float* OutValue, const FMaterialRenderContext& Context) const
{
	FMaterialParameterValue Value;
	if (GetParameterValue(EMaterialParameterType::Scalar, ParameterInfo, Value, Context))
	{
		*OutValue = Value.AsScalar();
		return true;
	}
	return false;
}

bool FMaterialRenderProxy::GetTextureValue(const FHashedMaterialParameterInfo& ParameterInfo, const UTexture** OutValue, const FMaterialRenderContext& Context) const
{
	FMaterialParameterValue Value;
	if (GetParameterValue(EMaterialParameterType::Texture, ParameterInfo, Value, Context))
	{
		*OutValue = Value.Texture;
		return true;
	}
	return false;
}

bool FMaterialRenderProxy::GetTextureValue(const FHashedMaterialParameterInfo& ParameterInfo, const URuntimeVirtualTexture** OutValue, const FMaterialRenderContext& Context) const
{
	FMaterialParameterValue Value;
	if (GetParameterValue(EMaterialParameterType::RuntimeVirtualTexture, ParameterInfo, Value, Context))
	{
		*OutValue = Value.RuntimeVirtualTexture;
		return true;
	}
	return false;
}

bool FMaterialRenderProxy::GetTextureValue(const FHashedMaterialParameterInfo& ParameterInfo, const USparseVolumeTexture** OutValue, const FMaterialRenderContext& Context) const
{
	FMaterialParameterValue Value;
	if (GetParameterValue(EMaterialParameterType::SparseVolumeTexture, ParameterInfo, Value, Context))
	{
		*OutValue = Value.SparseVolumeTexture;
		return true;
	}
	return false;
}

bool FMaterialRenderProxy::GetTextureCollectionValue(const FHashedMaterialParameterInfo& ParameterInfo, const UTextureCollection** OutValue, const FMaterialRenderContext& Context) const
{
	FMaterialParameterValue Value;
	if (GetParameterValue(EMaterialParameterType::TextureCollection, ParameterInfo, Value, Context))
	{
		*OutValue = Value.TextureCollection;
		return true;
	}
	return false;
}

bool FMaterialRenderProxy::GetParameterCollectionValue(const FHashedMaterialParameterInfo& ParameterInfo, const UMaterialParameterCollection** OutValue, const FMaterialRenderContext& Context) const
{
	FMaterialParameterValue Value;
	if (GetParameterValue(EMaterialParameterType::ParameterCollection, ParameterInfo, Value, Context))
	{
		*OutValue = Value.ParameterCollection;
		return true;
	}
	return false;
}

bool FMaterialRenderProxy::GetParameterShaderValue(EMaterialParameterType Type, const FHashedMaterialParameterInfo& ParameterInfo, UE::Shader::FValue& OutValue, const FMaterialRenderContext& Context) const
{
	FMaterialParameterValue Value;
	if (GetParameterValue(Type, ParameterInfo, Value, Context))
	{
		OutValue = Value.AsShaderValue();
		return true;
	}
	return false;
}

FName FMaterialRenderProxy::GetUserSceneTextureOutput(const FMaterial* Base) const
{
	FName Result = NAME_None;

	// Replacing tonemapper can't override output.
	if (Base->GetBlendableLocation() != BL_ReplacingTonemapper)
	{
		// UserSceneTexture output overrides are stored under key "NAME_None".  We store them in the override lookup to save space
		// in the base structure, by avoiding a separate field just for the output override.
		if (!GetUserSceneTextureOverride(Result) && Base)
		{
			// If no override was found, get the result from the base material
			Result = FName(Base->GetRenderingThreadShaderMap()->GetUserSceneTextureOutput());
		}
	}
	return Result;
}

EBlendableLocation FMaterialRenderProxy::GetBlendableLocation(const FMaterial* Base) const
{
	check(Base);
	return (EBlendableLocation)Base->GetBlendableLocation();
}

int32 FMaterialRenderProxy::GetBlendablePriority(const FMaterial* Base) const
{
	check(Base);
	return Base->GetBlendablePriority();
}

static void InvalidateMaterialRenderProxyExpressionCache(FMaterialRenderProxy* MaterialProxy)
{
	MaterialProxy->InvalidateUniformExpressionCache(false);
	
	UMaterialInterface::IterateOverActiveFeatureLevels([&](ERHIFeatureLevel::Type InFeatureLevel)
	{
		MaterialProxy->UpdateUniformExpressionCacheIfNeeded(InFeatureLevel);
	});
}

// Called before the next virtual texture update for a proxy that filled its uniforms with fallback values, so that it can finally allocate its full stacks.
static void OnVirtualTextureDeferredAllocationCB(void* Baton)
{
	InvalidateMaterialRenderProxyExpressionCache(static_cast<FMaterialRenderProxy*>(Baton));
}

void FMaterialRenderProxy::OnVirtualTextureDestroyedCB(const FVirtualTextureProducerHandle& ProducerHandle, void* Baton)
{
	FMaterialRenderProxy* MaterialProxy = static_cast<FMaterialRenderProxy*>(Baton);
	MaterialProxy->InvalidateUniformExpressionCache(false);
	// A destroyed producer can leave a stack's description unchanged, so nothing is kept across this evaluation.
	MaterialProxy->ReleaseVirtualTextureStacks();

	UMaterialInterface::IterateOverActiveFeatureLevels([MaterialProxy](ERHIFeatureLevel::Type InFeatureLevel)
	{
		MaterialProxy->UpdateUniformExpressionCacheIfNeeded(InFeatureLevel);
	});
}

void FMaterialRenderProxy::UpdateVirtualTextureCallbacks() const
{
	if (bHasVirtualTextureCallbacks)
	{
		UE::Materials::GetMaterialHost().RemoveAllVirtualTextureProducerDestroyedCallbacks(this);
		bHasVirtualTextureCallbacks = false;
	}

	// Removal is per proxy, so the producers of every feature level are registered again, once each.
	TArray<uint32, TInlineAllocator<8>> Producers;
	for (int32 FeatureLevelIndex = 0; FeatureLevelIndex < ERHIFeatureLevel::Num; ++FeatureLevelIndex)
	{
		for (const uint32 PackedProducerHandle : UniformExpressionCache[FeatureLevelIndex].WatchedVirtualTextureProducers)
		{
			Producers.AddUnique(PackedProducerHandle);
		}
	}
	for (const uint32 PackedProducerHandle : Producers)
	{
		UE::Materials::GetMaterialHost().AddVirtualTextureProducerDestroyedCallback(FVirtualTextureProducerHandle(PackedProducerHandle), &OnVirtualTextureDestroyedCB, const_cast<FMaterialRenderProxy*>(this));
		bHasVirtualTextureCallbacks = true;
	}

	// The removal also dropped the deferred allocation callback, which another feature level may still be waiting on.
	for (int32 FeatureLevelIndex = 0; FeatureLevelIndex < ERHIFeatureLevel::Num && !bMarkedTransient; ++FeatureLevelIndex)
	{
		if (!UniformExpressionCache[FeatureLevelIndex].VTAllocationFallbacks.IsEmpty())
		{
			UE::Materials::GetMaterialHost().AddVirtualTextureDeferredAllocationCallback(&OnVirtualTextureDeferredAllocationCB, const_cast<FMaterialRenderProxy*>(this));
			bHasVirtualTextureCallbacks = true;
			break;
		}
	}
}

void FMaterialRenderProxy::ReleaseVirtualTextureCallbacks() const
{
	if (bHasVirtualTextureCallbacks)
	{
		UE::Materials::GetMaterialHost().RemoveAllVirtualTextureProducerDestroyedCallbacks(this);
		bHasVirtualTextureCallbacks = false;
	}

	for (int32 FeatureLevelIndex = 0; FeatureLevelIndex < ERHIFeatureLevel::Num; ++FeatureLevelIndex)
	{
		UniformExpressionCache[FeatureLevelIndex].WatchedVirtualTextureProducers.Reset();
	}
}

void FMaterialRenderProxy::ReleaseVirtualTextureStacks()
{
	UE::TScopeLock Lock(Mutex);

	ReleaseVirtualTextureCallbacks();

	for (int32 FeatureLevelIndex = 0; FeatureLevelIndex < ERHIFeatureLevel::Num; ++FeatureLevelIndex)
	{
		UniformExpressionCache[FeatureLevelIndex].ResetAllocatedVTs();
	}
}

static void OnTagChangedCB(void* Baton)
{
	InvalidateMaterialRenderProxyExpressionCache(static_cast<FMaterialRenderProxy*>(Baton));
}

IAllocatedVirtualTexture* FMaterialRenderProxy::GetPreallocatedVTStack(const FMaterialRenderContext& Context, const FMaterialUniformView& Uniforms, const FMaterialVirtualTextureStack& VTStack, TArray<uint32>& InOutWatchedProducers) const
{
	check(VTStack.IsPreallocatedStack());

	const URuntimeVirtualTexture* Texture;
	VTStack.GetTextureValue(Context, Uniforms, Texture);

	if (Texture == nullptr)
	{
		return nullptr;
	}

	if (!bMarkedTransient)
	{
		InOutWatchedProducers.AddUnique(Texture->GetProducerHandle().PackedValue);
	}

	return Texture->GetAllocatedVirtualTexture();
}

bool FMaterialRenderProxy::GetVTStackDescription(FMaterialRenderContext const& InContext, FMaterialUniformView const& InUniforms, FMaterialVirtualTextureStack const& InVTStack, FAllocatedVTDescription& OutDescription) const
{
	check(!InVTStack.IsPreallocatedStack());
	const uint32 NumLayers = InVTStack.GetNumLayers();
	if (NumLayers == 0u)
	{
		return false;
	}

	const UTexture* LayerTextures[VIRTUALTEXTURE_SPACE_MAXLAYERS] = { nullptr };
	InVTStack.GetTextureValues(InContext, InUniforms, LayerTextures);

	const UMaterialInterface* MaterialInterface = GetMaterialInterface();

	FAllocatedVTDescription& VTDesc = OutDescription;
	if (MaterialInterface)
	{
		VTDesc.Name = MaterialInterface->GetFName();
	}
	VTDesc.Dimensions = 2;
	VTDesc.NumTextureLayers = NumLayers;
	bool bFoundValidLayer = false;
	for (uint32 LayerIndex = 0u; LayerIndex < NumLayers; ++LayerIndex)
	{
		const UTexture* Texture = LayerTextures[LayerIndex];
		if (!Texture)
		{
			continue;
		}

		// GetResource() is safe to call from the render thread.
		const FTextureResource* TextureResource = Texture->GetResource();
		if (TextureResource)
		{
			const FVirtualTexture2DResource* VirtualTextureResourceForLayer = TextureResource->GetVirtualTexture2DResource();

			if (VirtualTextureResourceForLayer == nullptr)
			{
				// The placeholder used during async texture compilation is expected to be of the wrong type since
				// no VT infos are available until later in the compilation process. This will be resolved
				// once the final texture resource is available.
#if WITH_EDITOR
				if (!TextureResource->IsProxy())
#endif
				{
					UE_LOGF(LogMaterial, Warning, "Material '%ls' expects texture '%ls' to be Virtual",
						*GetFriendlyName(), *Texture->GetName());
				}
				continue;
			}
			else
			{
				FVirtualTextureProducerHandle ProducerHandle;
				uint32 TileSize = 0;
				uint32 BorderSize = 0;
				bool bSRGB = false;
				FRHISamplerState* Sampler = nullptr;
				UE::Materials::GetMaterialHost().GetVirtualTexture2DLayout(*VirtualTextureResourceForLayer, ProducerHandle, TileSize, BorderSize, bSRGB, Sampler);

				// All tile sizes need to match
				check(!bFoundValidLayer || VTDesc.TileSize == TileSize);
				check(!bFoundValidLayer || VTDesc.TileBorderSize == BorderSize);

				if (ProducerHandle.IsValid())
				{
					VTDesc.TileSize = TileSize;
					VTDesc.TileBorderSize = BorderSize;
					VTDesc.ProducerHandle[LayerIndex] = ProducerHandle;
					VTDesc.ProducerLayerIndex[LayerIndex] = 0u;
					bFoundValidLayer = true;
				}
			}
		}
	}

	return bFoundValidLayer;
}


void FMaterialRenderProxy::EvaluateUniformExpressions(FRHICommandListBase& RHICmdList, FUniformExpressionCache& OutUniformExpressionCache, const FMaterialRenderContext& Context, FUniformExpressionCacheAsyncUpdater* Updater) const
{
	SCOPE_CYCLE_COUNTER(STAT_CacheUniformExpressions);

	TRACE_CPUPROFILER_EVENT_SCOPE(FMaterialRenderProxy::EvaluateUniformExpressions);

	// Retrieve the material's uniform expression set.
	FMaterialShaderMap* ShaderMap = Context.Material.GetRenderingThreadShaderMap();
	const FMaterialCompilationOutput& CompilationOutput = ShaderMap->GetCompilationOutput();
	const FUniformExpressionSet& UniformExpressionSet = CompilationOutput.UniformExpressionSet;
	const FMaterialUniformTable* UniformTable = CompilationOutput.UsesUniformTable() ? &CompilationOutput.UniformTable : nullptr;

#if UE_RENDER_TRACING_ENABLED
	// Captured before the buffers can be replaced below, only to be traced as IDs. They may have been released by the time we emit the event.
	const FRHIUniformBuffer* PreviousUniformBuffer = OutUniformExpressionCache.UniformBuffer.GetReference();
	const FRHIUniformBuffer* PreviousUniformBufferVS = OutUniformExpressionCache.UniformBufferVS.GetReference();
#endif

	// Initialize this to null, and set it to its final value (ShaderMap) at the end of the function.  The goal is to increase the timing window where
	// we can detect thread safety bugs where the uniform expression cache is accessed while the expressions are being evaluated.  Bugs will typically
	// manifest as an assert in FMaterialShader::GetShaderBindings, called from various mesh draw command generation logic.
	OutUniformExpressionCache.CachedUniformExpressionShaderMap = nullptr;

	const FMaterialUniformView Uniforms = ShaderMap->GetUniforms();
	const TConstArrayView<FMaterialVirtualTextureStack> VTStacks = Uniforms.GetVTStacks();

	if (GForceRefreshTextureStacksOnMaterialRecache != 0)
	{
		OutUniformExpressionCache.ResetAllocatedVTs();
	}

	// A stack whose description is unchanged keeps its allocated virtual texture. What is left in this list after the stacks are resolved is released.
	TArray<IAllocatedVirtualTexture*, TInlineAllocator<8>> PreviousOwnedAllocatedVTs(OutUniformExpressionCache.OwnedAllocatedVTs);
	OutUniformExpressionCache.AllocatedVTs.Empty(VTStacks.Num());
	OutUniformExpressionCache.OwnedAllocatedVTs.Empty(VTStacks.Num());
	OutUniformExpressionCache.VTAllocationFallbacks.Reset();

	TArray<uint32> WatchedProducers;

	for (const FMaterialVirtualTextureStack& VTStack : VTStacks)
	{
		IAllocatedVirtualTexture* AllocatedVT = nullptr;
		if (VTStack.IsPreallocatedStack())
		{
			AllocatedVT = GetPreallocatedVTStack(Context, Uniforms, VTStack, WatchedProducers);
		}
		else
		{
			FAllocatedVTDescription VTDesc;
			if (GetVTStackDescription(Context, Uniforms, VTStack, VTDesc))
			{
				if (!bMarkedTransient)
				{
					for (uint32 LayerIndex = 0u; LayerIndex < VTDesc.NumTextureLayers; ++LayerIndex)
					{
						if (VTDesc.ProducerHandle[LayerIndex].IsValid())
						{
							WatchedProducers.AddUnique(VTDesc.ProducerHandle[LayerIndex].PackedValue);
						}
					}
				}

				const int32 PreviousIndex = PreviousOwnedAllocatedVTs.IndexOfByPredicate([&VTDesc](IAllocatedVirtualTexture const* PreviousAllocatedVT)
				{
					return PreviousAllocatedVT->GetDescription() == VTDesc;
				});

				if (PreviousIndex != INDEX_NONE)
				{
					AllocatedVT = PreviousOwnedAllocatedVTs[PreviousIndex];
					PreviousOwnedAllocatedVTs.RemoveAtSwap(PreviousIndex, EAllowShrinking::No);
#if COUNTERSTRACE_ENABLED
					GNumVTStacksKept.fetch_add(1, std::memory_order_relaxed);
#endif
				}
				else
				{
					FVTAllocationFallback Fallback;
					AllocatedVT = UE::Materials::GetMaterialHost().TryAllocateVirtualTexture(RHICmdList, VTDesc, Fallback);
					if (AllocatedVT != nullptr)
					{
#if COUNTERSTRACE_ENABLED
						GNumVTStacksAllocated.fetch_add(1, std::memory_order_relaxed);
#endif
					}
					else
					{
						// The virtual texture update is running, so the stack can't be allocated yet. The uniforms are filled with its fallback colors until the retry below.
						OutUniformExpressionCache.VTAllocationFallbacks.SetNum(VTStacks.Num());
						OutUniformExpressionCache.VTAllocationFallbacks[OutUniformExpressionCache.AllocatedVTs.Num()] = Fallback;
					}
				}

				if (AllocatedVT != nullptr)
				{
					OutUniformExpressionCache.OwnedAllocatedVTs.Add(AllocatedVT);
				}
			}
		}
		OutUniformExpressionCache.AllocatedVTs.Add(AllocatedVT);
	}

	for (IAllocatedVirtualTexture* PreviousAllocatedVT : PreviousOwnedAllocatedVTs)
	{
		UE::Materials::GetMaterialHost().DestroyVirtualTexture(PreviousAllocatedVT);
	}

	for (const FMaterialCacheTagStack& Stack : Uniforms.GetMaterialCacheTagStacks())
	{
		// Subscribe to tag changes which require rebinding
		UE::Materials::GetMaterialHost().AddMaterialCacheTagInvalidationCallback(Stack.TagGuid, &OnTagChangedCB, const_cast<FMaterialRenderProxy*>(this));
		bHasMaterialCacheCallbacks = true;
	}

	if (!Uniforms.GetMaterialCacheFieldStacks().IsEmpty())
	{
		UE::Materials::GetMaterialHost().AddMaterialCacheFieldInvalidationCallback(&OnTagChangedCB, const_cast<FMaterialRenderProxy*>(this));
		bHasMaterialCacheCallbacks = true;
	}

	for (int32 VTCIndex = 0; VTCIndex < Uniforms.GetNumTextureCollections(); ++VTCIndex)
	{
		const FMaterialTextureCollectionParameterInfo& Parameter = Uniforms.GetTextureCollectionParameters()[VTCIndex];
		if (!Parameter.bIsVirtualCollection)
		{
			continue;
		}

		const UTextureCollection* Texture = nullptr;
		Uniforms.GetTextureCollectionValue(VTCIndex, Context, Context.Material, Texture);

		// May not be bound, but must be a VTC
		FVirtualTextureProducerHandle ProducerHandle;
		const FTextureCollectionResource* Resource = Texture && ensure(Texture->IsVirtualCollection()) ? Texture->GetResource() : nullptr;
		if (!Resource || !Resource->GetVirtualProducerHandle(ProducerHandle))
		{
			continue;
		}

		// Subscribe to VT destruction
		WatchedProducers.AddUnique(ProducerHandle.PackedValue);
	}

	if (OutUniformExpressionCache.WatchedVirtualTextureProducers != WatchedProducers)
	{
		OutUniformExpressionCache.WatchedVirtualTextureProducers = MoveTemp(WatchedProducers);
		UpdateVirtualTextureCallbacks();
	}

	// A transient proxy can be deleted on another thread at the end of the frame, while the callbacks are called.
	// The next transient proxy finds the stacks that were deferred here, the virtual texture system allocates them before the next update.
	if (!OutUniformExpressionCache.VTAllocationFallbacks.IsEmpty() && !bMarkedTransient)
	{
		// Evaluate again before the next virtual texture update, when the stacks can be allocated. The retry is removed along with the producer callbacks.
		UE::Materials::GetMaterialHost().AddVirtualTextureDeferredAllocationCallback(&OnVirtualTextureDeferredAllocationCB, const_cast<FMaterialRenderProxy*>(this));
		bHasVirtualTextureCallbacks = true;
	}

	const FRHIUniformBufferLayout* UniformBufferLayout = ShaderMap->GetUniformBufferLayout();
	const FRHIUniformBufferLayout* UniformBufferLayoutVS = ShaderMap->GetUniformBufferLayoutVS();

	auto ValidateLayout = [](FUniformBufferRHIRef& UniformBuffer, const FRHIUniformBufferLayout* UniformBufferLayout)
	{
		if (IsValidRef(UniformBuffer))
		{
			if (!UniformBuffer->IsValid())
			{
				UE_LOGF(LogMaterial, Fatal, "The Uniformbuffer needs to be valid if it has been set");
			}

			/**
			 * The actual pointer may not match because there are cases(in the editor, during the shader compilation) when material's shader map gets updated without proxy's cache
			 * getting invalidated, but the layout contents must match.
			 */
#if WITH_EDITOR
			/**
			 * If we are in the editor, this is likely occuring due to a mismatch of buffer invalidations and the type of shaders that need processing, so we can safely reset the
			 * Buffer layout to avoid any engine crashes. However we still want this check in project builds for safety when doing QA passes.
			 */
			if (UniformBuffer->GetLayoutPtr() != UniformBufferLayout || *UniformBuffer->GetLayoutPtr() != *UniformBufferLayout)
			{
				ReleaseCachedUniformBuffer(UniformBuffer);
			}
#else
#if WITH_RUNTIME_FEATURE_LEVEL_SWITCH
			// A stale or absent layout means the per-level cache lifecycle regressed; drop the buffer so it is rebuilt against the current layout.
			if (AllowRuntimeFeatureLevelSwitch() &&
				(UniformBufferLayout == nullptr || (UniformBuffer->GetLayoutPtr() != UniformBufferLayout && *UniformBuffer->GetLayoutPtr() != *UniformBufferLayout)))
			{
				UE_LOGF(LogMaterial, Error, "FLSwitch: stale uniform buffer layout (cached '%ls', current '%ls'); rebuilding",
					*UniformBuffer->GetLayoutPtr()->GetDebugName(), UniformBufferLayout ? *UniformBufferLayout->GetDebugName() : TEXT("<none>"));
				ReleaseCachedUniformBuffer(UniformBuffer);
			}
			else
#endif
			{
				check(UniformBuffer->GetLayoutPtr() == UniformBufferLayout || *UniformBuffer->GetLayoutPtr() == *UniformBufferLayout);
			}
#endif
		}
	};

	ValidateLayout(OutUniformExpressionCache.UniformBuffer, UniformBufferLayout);
	ValidateLayout(OutUniformExpressionCache.UniformBufferVS, UniformBufferLayoutVS);

	const FCompactUniformExpressionSet* CompactUniformsVS = ShaderMap->GetUniforms().GetCompactUniformsVS();
	bool bShouldHaveDedicatedMaterialUB = (CompactUniformsVS != nullptr && !CompactUniformsVS->CompactionSegments.IsEmpty());

	if (Updater)
	{
		if (!IsValidRef(OutUniformExpressionCache.UniformBuffer))
		{
			OutUniformExpressionCache.UniformBuffer = RHICreateUniformBuffer(nullptr, UniformBufferLayout, UniformBuffer_MultiFrame);
		}

		if (bShouldHaveDedicatedMaterialUB)
		{
			if (!IsValidRef(OutUniformExpressionCache.UniformBufferVS))
			{
				OutUniformExpressionCache.UniformBufferVS = RHICreateUniformBuffer(nullptr, UniformBufferLayoutVS, UniformBuffer_MultiFrame);
			}
		}
		else
		{
			OutUniformExpressionCache.UniformBufferVS = nullptr;
		}

		Updater->Add(&OutUniformExpressionCache, &CompilationOutput, UniformBufferLayout, UniformBufferLayoutVS, Context);
	}
	else if (UniformTable)
	{
		FMemMark Mark(FMemStack::Get());
		if (!bShouldHaveDedicatedMaterialUB)
		{
			OutUniformExpressionCache.UniformBufferVS = nullptr;
		}
		UpdateUniformBuffers(RHICmdList, Context, *UniformTable, OutUniformExpressionCache.AllocatedVTs, OutUniformExpressionCache.VTAllocationFallbacks, *UniformBufferLayout, bShouldHaveDedicatedMaterialUB ? UniformBufferLayoutVS : nullptr, OutUniformExpressionCache.UniformBuffer, OutUniformExpressionCache.UniformBufferVS);
	}
	else
	{
		FMemMark Mark(FMemStack::Get());
		uint32 TempBufferSize = UniformBufferLayout->ConstantBufferSize + UniformExpressionSet.GetTemporaryBufferSize() * (4 * sizeof(float));
		uint8* TempBuffer = FMemStack::Get().PushBytes(TempBufferSize, SHADER_PARAMETER_STRUCT_ALIGNMENT);
		UniformExpressionSet.FillUniformBuffer(Context, OutUniformExpressionCache, UniformBufferLayout, TempBuffer, TempBufferSize);

		auto CreateOrUpdateUniformBuffer = [](FRHICommandListBase& RHICmdList, FUniformBufferRHIRef& UniformBuffer, const uint8* TempBuffer, const FRHIUniformBufferLayout* UniformBufferLayout)
		{
			if (IsValidRef(UniformBuffer))
			{
				RHICmdList.UpdateUniformBuffer(UniformBuffer, TempBuffer);
			}
			else
			{
				UniformBuffer = RHICreateUniformBuffer(TempBuffer, UniformBufferLayout, UniformBuffer_MultiFrame);
			}

		};

		CreateOrUpdateUniformBuffer(RHICmdList, OutUniformExpressionCache.UniformBuffer, TempBuffer, UniformBufferLayout);

		if (bShouldHaveDedicatedMaterialUB)
		{
			uint8* UniformsVSTempBuffer = FMemStack::Get().PushBytes(UniformBufferLayoutVS->ConstantBufferSize, SHADER_PARAMETER_STRUCT_ALIGNMENT);
			FUniformExpressionSet::CompactUniformBuffer(UniformsVSTempBuffer, UniformBufferLayoutVS->ConstantBufferSize, TempBuffer, UniformBufferLayout->ConstantBufferSize, *CompactUniformsVS);
				
			CreateOrUpdateUniformBuffer(RHICmdList, OutUniformExpressionCache.UniformBufferVS, UniformsVSTempBuffer, UniformBufferLayoutVS);
		}
		else
		{
			OutUniformExpressionCache.UniformBufferVS = nullptr;
		}
	}

	EvaluateParameterCollections(RHICmdList, OutUniformExpressionCache, Context, Updater);

	// Deliberately set this last, see comment above where it's initialized to nullptr
	OutUniformExpressionCache.CachedUniformExpressionShaderMap = ShaderMap;

	++UniformExpressionCacheSerialNumber;

	IF_RENDER_TRACING_ENABLED(RenderTracing::MaterialUniformExpressionsEvaluated(*this, Context.Material, *ShaderMap, PreviousUniformBuffer, PreviousUniformBufferVS, OutUniformExpressionCache));
}

void FMaterialRenderProxy::EvaluateParameterCollections(FRHICommandListBase& RHICmdList, FUniformExpressionCache& OutUniformExpressionCache, const FMaterialRenderContext& Context, FUniformExpressionCacheAsyncUpdater* Updater) const
{
	FMaterialShaderMap* ShaderMap = Context.Material.GetRenderingThreadShaderMap();
	OutUniformExpressionCache.ParameterCollections = TArray<FGuid>(ShaderMap->GetUniforms().GetParameterCollections());
}

void FMaterialRenderProxy::CacheUniformExpressions(FRHICommandListBase& RHICmdList, bool bRecreateUniformBuffer, uint64 MaterialUpdateID)
{
	// Register the render proxy's as a render resource so it can receive notifications to free the uniform buffer.
	InitResource(RHICmdList);

	bool bUsingNewLoader = FPlatformProperties::RequiresCookedData();

	check((bUsingNewLoader && GIsInitialLoad) || // The EDL at boot time maybe not load the default materials first; we need to intialize materials before the default materials are done
		UMaterial::GetDefaultMaterial(MD_Surface));


	if (IsMarkedForGarbageCollection())
	{
		UE_LOGF(LogMaterial, Fatal, "Cannot queue the Expression Cache for Material %ls when it is about to be deleted", *MaterialName);
	}
	StartCacheUniformExpressions();

	DeferredUniformExpressionCacheRequestsMutex.Lock();
	DeferredUniformExpressionCacheRequests.Add(this);
	DeferredUniformExpressionCacheRequestsMutex.Unlock();

	InvalidateUniformExpressionCache(bRecreateUniformBuffer, MaterialUpdateID);

	if (!GDeferUniformExpressionCaching)
	{
		FMaterialRenderProxy::UpdateDeferredCachedUniformExpressions(RHICmdList);
	}
}

void FMaterialRenderProxy::CacheUniformExpressions_GameThread(bool bRecreateUniformBuffer)
{
	if (FApp::CanEverRender())
	{
		UE_LOGF(LogMaterial, VeryVerbose, "Caching uniform expressions for material: %ls", *GetFriendlyName());

		// Recaches requested within a material update context are attributed to it, including the ones requested through virtual calls such as
		// UMaterialInterface::RecacheUniformExpressions(), which can't carry the ID.
		uint64 MaterialUpdateID = 0;
		IF_RENDER_TRACING_ENABLED(MaterialUpdateID = UE::Materials::GetMaterialHost().GetActiveMaterialUpdateTraceID());

		FMaterialRenderProxy* RenderProxy = this;
		ENQUEUE_RENDER_COMMAND(FCacheUniformExpressionsCommand)(
			[RenderProxy, bRecreateUniformBuffer, MaterialUpdateID](FRHICommandListImmediate& RHICmdList)
		{
			RenderProxy->CacheUniformExpressions(RHICmdList, bRecreateUniformBuffer, MaterialUpdateID);
		});
	}
}

bool FMaterialRenderProxy::GetProfileIdByParameterName(const FHashedMaterialParameterInfo& ParameterInfo, float& OutProfileId) const
{
	// Only the name matters: a profile used inside a material layer has a parameter that belongs to the layer.

	// The parameter without a profile's name
	static const FName NameSubsurfaceProfile = UE::Materials::GetSubsurfaceProfileParameterName();
	if (ParameterInfo.Name == NameSubsurfaceProfile)
	{
		// With Substrate, materials with hidden conversion still use this parameter. SubsurfaceProfileRT is then only the override,
		// so without one the profile is the first of the list.
		const bool bUseList = Substrate::IsSubstrateEnabled() && !SubsurfaceProfileRT.Profile;
		const UE::Materials::FMaterialProfileRef FirstProfile = SubsurfaceProfilesRT.Num() > 0 ? SubsurfaceProfilesRT[0] : UE::Materials::FMaterialProfileRef();
		OutProfileId = (bUseList ? FirstProfile : SubsurfaceProfileRT).GetProfileId();
		return true;
	}

	// A material can have both kinds of profile, so a name that isn't a subsurface profile can still be a specular one.
	for (int32 It = 0; It < SubsurfaceProfilesRT.Num(); ++It)
	{
		if (ParameterInfo.Name == SubsurfaceProfilesParameterNamesRT[It])
		{
			OutProfileId = (SubsurfaceProfileRT.Profile ? SubsurfaceProfileRT : SubsurfaceProfilesRT[It]).GetProfileId();
			return true;
		}
	}
	for (int32 It = 0; It < SpecularProfilesRT.Num(); ++It)
	{
		if (ParameterInfo.Name == SpecularProfilesParameterNamesRT[It])
		{
			OutProfileId = (SpecularProfileOverrideRT.Profile ? SpecularProfileOverrideRT : SpecularProfilesRT[It]).GetProfileId();
			return true;
		}
	}
	return false;
}

void FMaterialRenderProxy::InvalidateUniformExpressionCache(bool bRecreateUniformBuffer, uint64 MaterialUpdateID)
{
	GUniformExpressionCacheAsyncUpdateTask.Wait();

	// Async RDG tasks can call FMaterialShader::SetParameters which touch the material uniform expression cache.
	FRDGBuilder::WaitForAsyncExecuteTask();

#if WITH_EDITOR
	UE::Materials::GetMaterialHost().OnMaterialRenderProxyInvalidated(this);
#endif

	UE::TScopeLock Lock(Mutex);

	if (GForceRefreshTextureStacksOnMaterialRecache != 0)
	{
		ReleaseVirtualTextureCallbacks();
	}

	if (bHasMaterialCacheCallbacks)
	{
		UE::Materials::GetMaterialHost().RemoveMaterialCacheInvalidationCallbacks(this);
		bHasMaterialCacheCallbacks = false;
	}

	++UniformExpressionCacheSerialNumber;

#if UE_RENDER_TRACING_ENABLED
	// Recreation releases the uniform buffers. Without it, the next evaluation updates them in place, unless it replaces them (layout mismatch,
	// vertex shader buffer no longer needed), which MaterialUniformExpressionsEvaluated() records through the previous buffer IDs.
	if (bRecreateUniformBuffer)
	{
		RenderTracing::MaterialUniformExpressionCacheInvalidated(MaterialUpdateID, *this);
	}
#endif

	for (int32 i = 0; i < ERHIFeatureLevel::Num; ++i)
	{
		UniformExpressionCache[i].CachedUniformExpressionShaderMap = nullptr;
		if (GForceRefreshTextureStacksOnMaterialRecache == 0)
		{
			// The owned allocated virtual textures and the producer callbacks are kept for the next evaluation, which releases the ones it no longer needs.
			UniformExpressionCache[i].AllocatedVTs.Reset();
		}
		else
		{
			UniformExpressionCache[i].ResetAllocatedVTs();
		}

		if (bRecreateUniformBuffer)
		{
			// This is required if the FMaterial is being recompiled (the uniform buffer layout will change).
			// This should only be done if the calling code is using FMaterialUpdateContext to recreate the rendering state of primitives using this material, 
			// Since cached mesh commands also cache uniform buffer pointers.
			ReleaseCachedUniformBuffer(UniformExpressionCache[i].UniformBuffer);
			ReleaseCachedUniformBuffer(UniformExpressionCache[i].UniformBufferVS);
		}
	}
}

const FMaterial* FMaterialRenderProxy::UpdateUniformExpressionCacheIfNeeded(FRHICommandListBase& RHICmdList, ERHIFeatureLevel::Type InFeatureLevel) const
{
	// Don't cache uniform expressions if an entirely different FMaterialRenderProxy is going to be used for rendering
	const FMaterial* Material = GetMaterialNoFallback(InFeatureLevel);
	// Note: We would actually need to compare the FMaterialShaderMapId of both shader maps but a simple pointer compare also works
	// because shader maps are currently swapped out whenever they are modified.
	UE::TScopeLock Lock(Mutex);
	if (Material && Material->GetRenderingThreadShaderMap() != UniformExpressionCache[InFeatureLevel].CachedUniformExpressionShaderMap)
	{
		// Async RDG tasks can call FMaterialShader::SetParameters which touch the material uniform expression cache.
		FRDGBuilder::WaitForAsyncExecuteTask();
		FMaterialRenderContext MaterialRenderContext(this, *Material, GIsEditor);
		EvaluateUniformExpressions(RHICmdList, UniformExpressionCache[InFeatureLevel], MaterialRenderContext, nullptr);
	}

	return Material;
}

void FMaterialRenderProxy::UpdateUniformExpressionCacheIfNeeded(ERHIFeatureLevel::Type InFeatureLevel) const
{
	UpdateUniformExpressionCacheIfNeeded(FRHICommandListImmediate::Get(), InFeatureLevel);
}

FMaterialRenderProxy::FMaterialRenderProxy(FString InMaterialName)
	: MaterialName(MoveTemp(InMaterialName))
	, MarkedForGarbageCollection(0)
	, DeletedFlag(0)
	, bMarkedTransient(false)
	, bHasVirtualTextureCallbacks(false)
	, bHasMaterialCacheCallbacks(false)
{
	IF_RENDER_TRACING_ENABLED(RenderTracing::MaterialRenderProxyCreated(*this));
}

FMaterialRenderProxy::~FMaterialRenderProxy()
{
	// We only wait on deletions happening on the render thread. Async deletions can happen during scene render shutdown and those are waited on explicitly.
	if (IsInRenderingThread())
	{
		GUniformExpressionCacheAsyncUpdateTask.Wait();
	}

	if (IsInitialized())
	{
		ReleaseResource();
	}

	ReleaseVirtualTextureCallbacks();

	if (bHasMaterialCacheCallbacks)
	{
		UE::Materials::GetMaterialHost().RemoveMaterialCacheInvalidationCallbacks(this);
		bHasMaterialCacheCallbacks = false;
	}

	IF_RENDER_TRACING_ENABLED(RenderTracing::MaterialRenderProxyDestroyed(*this));

	DeletedFlag = -1;
}

void FMaterialRenderProxy::InitRHI(FRHICommandListBase& RHICmdList)
{
#if WITH_EDITOR
	// MaterialRenderProxyMap is only used by shader compiling
	if (!FPlatformProperties::RequiresCookedData())
	{
		FScopeLock Locker(&MaterialRenderProxyMapLock);
		FMaterialRenderProxy::MaterialRenderProxyMap.Add(this);
	}
#endif // WITH_EDITOR
}

/** Requests waiting for a material rendering-thread shader map. Guarded by DeferredUniformExpressionCacheRequestsMutex. */
static TSet<FMaterialRenderProxy*> GPendingShaderMapUniformExpressionCacheRequests;

void FMaterialRenderProxy::CancelCacheUniformExpressions()
{
	DeferredUniformExpressionCacheRequestsMutex.Lock();
	DeferredUniformExpressionCacheRequests.Remove(this);
	GPendingShaderMapUniformExpressionCacheRequests.Remove(this);
	DeferredUniformExpressionCacheRequestsMutex.Unlock();
}

void FMaterialRenderProxy::ReleaseRHI()
{
#if WITH_EDITOR
	if (!FPlatformProperties::RequiresCookedData())
	{
		FScopeLock Locker(&MaterialRenderProxyMapLock);
		FMaterialRenderProxy::MaterialRenderProxyMap.Remove(this);
	}
#endif // WITH_EDITOR

	DeferredUniformExpressionCacheRequestsMutex.Lock();
	bool bRemoved = DeferredUniformExpressionCacheRequests.Remove(this) != 0;
	bRemoved |= GPendingShaderMapUniformExpressionCacheRequests.Remove(this) != 0;
	DeferredUniformExpressionCacheRequestsMutex.Unlock();

	if (bRemoved)
	{
		// Notify that we're finished with this inflight cache request, because the object is being released
		FinishCacheUniformExpressions();
	}

	InvalidateUniformExpressionCache(true);
	ReleaseVirtualTextureStacks();

	FExternalTextureRegistry::Get().RemoveMaterialRenderProxyReference(this);
}

void FMaterialRenderProxy::ReleaseResource()
{
	ReleaseResourceFlag = -1;
	FRenderResource::ReleaseResource();
	ReleaseVirtualTextureCallbacks();

	if (bHasMaterialCacheCallbacks)
	{
		UE::Materials::GetMaterialHost().RemoveMaterialCacheInvalidationCallbacks(this);
		bHasMaterialCacheCallbacks = false;
	}
}


const FMaterial& FMaterialRenderProxy::GetMaterialWithFallback(ERHIFeatureLevel::Type InFeatureLevel, const FMaterialRenderProxy*& OutFallbackMaterialRenderProxy) const
{
	const FMaterial* BaseMaterial = GetMaterialNoFallback(InFeatureLevel);
	const FMaterial* Material = BaseMaterial;
	if (!Material || !Material->IsRenderingThreadShaderMapComplete())
	{
		const FMaterialRenderProxy* FallbackMaterialProxy = this;
		do
		{
			const FMaterialRenderProxy* PreviousProxy = FallbackMaterialProxy;
			FallbackMaterialProxy = FallbackMaterialProxy->GetFallback(InFeatureLevel);
			if (FallbackMaterialProxy == nullptr)
			{
				UE_LOGF(LogMaterial, Fatal, "GetMaterialWithFallback: no complete fallback for material '%ls' (walk ended at '%ls') at feature level %d",
					*GetMaterialName(), *PreviousProxy->GetMaterialName(), (int32)InFeatureLevel);
			}
			Material = FallbackMaterialProxy->GetMaterialNoFallback(InFeatureLevel);
		} while (!Material || !Material->IsRenderingThreadShaderMapComplete());
		OutFallbackMaterialRenderProxy = FallbackMaterialProxy;

#if WITH_EDITOR
		if (BaseMaterial)
		{
			BaseMaterial->SubmitCompileJobs_RenderThread(EShaderCompileJobPriority::Normal);
		}
#endif // WITH_EDITOR
	}
	return *Material;
}

const FMaterial& FMaterialRenderProxy::GetIncompleteMaterialWithFallback(ERHIFeatureLevel::Type InFeatureLevel) const
{
	const FMaterial* Material = GetMaterialNoFallback(InFeatureLevel);
	if (!Material)
	{
		const FMaterialRenderProxy* FallbackMaterialProxy = this;
		do
		{
			const FMaterialRenderProxy* PreviousProxy = FallbackMaterialProxy;
			FallbackMaterialProxy = FallbackMaterialProxy->GetFallback(InFeatureLevel);
			if (FallbackMaterialProxy == nullptr)
			{
				UE_LOGF(LogMaterial, Fatal, "GetIncompleteMaterialWithFallback: no fallback with a shader map for material '%ls' (walk ended at '%ls') at feature level %d",
					*GetMaterialName(), *PreviousProxy->GetMaterialName(), (int32)InFeatureLevel);
			}
			Material = FallbackMaterialProxy->GetMaterialNoFallback(InFeatureLevel);
		} while (!Material);
	}
	return *Material;
}

/** Feature levels whose uniform expression caches a proxy keeps live: only the switched level under a runtime feature-level switch, otherwise every active level. */
template <typename FunctionType>
static void IterateOverUniformExpressionCacheFeatureLevels(FunctionType InHandler)
{
#if WITH_RUNTIME_FEATURE_LEVEL_SWITCH
	if (AllowRuntimeFeatureLevelSwitch())
	{
		InHandler(GetRuntimeSwitchedFeatureLevel());
		return;
	}
#endif
	UMaterialInterface::IterateOverActiveFeatureLevels(InHandler);
}

static void EvaluateUniformExpressionsForActiveFeatureLevels(FRHICommandListBase& RHICmdList, FMaterialRenderProxy& MaterialProxy, FUniformExpressionCacheAsyncUpdater* Updater, bool& bOutShaderMapPending)
{
	bOutShaderMapPending = false;

	IterateOverUniformExpressionCacheFeatureLevels([&](ERHIFeatureLevel::Type InFeatureLevel)
	{
		// Don't bother caching if we'll be falling back to a different FMaterialRenderProxy for rendering anyway
		const FMaterial* Material = MaterialProxy.GetMaterialNoFallback(InFeatureLevel);
		if (!Material || !Material->GetRenderingThreadShaderMap())
		{
			// Keep the request only while a shader map may still arrive; retiring it early would strand the invalidated cache until an unrelated recache.
			if (MaterialProxy.IsAwaitingRenderingThreadShaderMap(InFeatureLevel))
			{
				bOutShaderMapPending = true;
			}
			return;
		}

		FUniformExpressionCache& UniformExpressionCache = MaterialProxy.UniformExpressionCache[(int32)InFeatureLevel];
		if (UniformExpressionCache.CachedUniformExpressionShaderMap == Material->GetRenderingThreadShaderMap())
		{
			return;
		}

		FMaterialRenderContext MaterialRenderContext(&MaterialProxy, *Material, GIsEditor);
		MaterialProxy.EvaluateUniformExpressions(RHICmdList, UniformExpressionCache, MaterialRenderContext, Updater);
	});
}

void FMaterialRenderProxy::UpdateDeferredCachedUniformExpressions(FRHICommandListBase& RHICmdList, UE::Tasks::FTask* TaskIfAsync)
{
	LLM_SCOPE(ELLMTag::Materials);

#if COUNTERSTRACE_ENABLED
	// The totals up to the previous call. The evaluations below can run in a task, and the next call, one frame later, emits them.
	TRACE_COUNTER_SET_ALWAYS(VTMaterialStacksKept, GNumVTStacksKept.load(std::memory_order_relaxed));
	TRACE_COUNTER_SET_ALWAYS(VTMaterialStacksAllocated, GNumVTStacksAllocated.load(std::memory_order_relaxed));
#endif

	const bool bAllowAsyncUpdate = RHICmdList.IsImmediate() && GUniformExpressionCacheAsyncUpdateTask.IsEnabled();

	FRHICommandListBase* RHICmdListTask = &RHICmdList;

	// Create an async command list when immediate command list is supplied and async update is allowed.
	if (bAllowAsyncUpdate)
	{
		RHICmdListTask = new FRHICommandList(FRHIGPUMask::All());
		RHICmdListTask->SwitchPipeline(ERHIPipeline::Graphics);
	}
	else
	{
		GUniformExpressionCacheAsyncUpdateTask.Wait();
	}

	DeferredUniformExpressionCacheRequestsMutex.Lock();
	TSet<FMaterialRenderProxy*> UniformExpressions = MoveTemp(DeferredUniformExpressionCacheRequests);
	UniformExpressions.Append(MoveTemp(GPendingShaderMapUniformExpressionCacheRequests));
	GPendingShaderMapUniformExpressionCacheRequests.Reset();
	DeferredUniformExpressionCacheRequestsMutex.Unlock();

	auto EvaluateUniformExpressionsLambda = [RHICmdListTask, bAllowAsyncUpdate, UniformExpressions = MoveTemp(UniformExpressions)]
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(FMaterialRenderProxy::UpdateDeferredCachedUniformExpressions);
		CSV_SCOPED_TIMING_STAT_EXCLUSIVE(Material_UpdateDeferredCachedUniformExpressions);
		QUICK_SCOPE_CYCLE_COUNTER(STAT_UpdateDeferredCachedUniformExpressions);

		FTaskTagScope Scope(ETaskTag::EParallelRenderingThread);
		FUniformExpressionCacheAsyncUpdater Updater;
		FUniformExpressionCacheAsyncUpdater* UpdaterIfEnabled = bAllowAsyncUpdate ? &Updater : nullptr;

		for (TSet<FMaterialRenderProxy*>::TConstIterator It(UniformExpressions); It; ++It)
		{
			FMaterialRenderProxy* MaterialProxy = *It;
			if (MaterialProxy->IsDeleted())
			{
				UE_LOGF(LogMaterial, Fatal, "FMaterialRenderProxy deleted and GC mark was: %i", MaterialProxy->IsMarkedForGarbageCollection());
			}

			bool bShaderMapPending = false;
			EvaluateUniformExpressionsForActiveFeatureLevels(*RHICmdListTask, *MaterialProxy, UpdaterIfEnabled, bShaderMapPending);

			if (bShaderMapPending)
			{
				UE::TScopeLock Lock(DeferredUniformExpressionCacheRequestsMutex);
				GPendingShaderMapUniformExpressionCacheRequests.Add(MaterialProxy);
			}
			else
			{
				MaterialProxy->FinishCacheUniformExpressions();
			}
		}

		if (UpdaterIfEnabled)
		{
			UpdaterIfEnabled->Update(*RHICmdListTask);
		}
	};

	if (TaskIfAsync && bAllowAsyncUpdate)
	{
		*TaskIfAsync = UE::Tasks::Launch(UE_SOURCE_LOCATION, MoveTemp(EvaluateUniformExpressionsLambda));
	}
	else
	{
		EvaluateUniformExpressionsLambda();
	}

	if (bAllowAsyncUpdate)
	{
		FRHICommandListImmediate::Get(RHICmdList).QueueAsyncCommandListSubmit(RHICmdListTask);
	}
}

void FMaterialRenderProxy::UpdateDeferredCachedUniformExpressions()
{
	UpdateDeferredCachedUniformExpressions(FRHICommandListImmediate::Get());
}

static bool IsWaitingForRenderingThreadShaderMap(const FMaterialRenderProxy& MaterialProxy)
{
	bool bWaiting = false;

	IterateOverUniformExpressionCacheFeatureLevels([&MaterialProxy, &bWaiting](ERHIFeatureLevel::Type InFeatureLevel)
	{
		const FMaterial* Material = MaterialProxy.GetMaterialNoFallback(InFeatureLevel);
		if ((!Material || !Material->GetRenderingThreadShaderMap()) && MaterialProxy.IsAwaitingRenderingThreadShaderMap(InFeatureLevel))
		{
			bWaiting = true;
		}
	});

	return bWaiting;
}

void FMaterialRenderProxy::ReleaseCachedUniformBuffer(FUniformBufferRHIRef& UniformBuffer)
{
	if (IsValidRef(UniformBuffer))
	{
		UniformBuffer = nullptr;
#if WITH_EDITOR || WITH_ODSC
		++ReleasedUniformBufferSerialNumber;
#endif
	}
}

bool FMaterialRenderProxy::HasDeferredUniformExpressionCacheRequests()
{
	UE::TScopeLock Lock(DeferredUniformExpressionCacheRequestsMutex);

	if (DeferredUniformExpressionCacheRequests.Num() > 0)
	{
		return true;
	}

	for (const FMaterialRenderProxy* MaterialProxy : GPendingShaderMapUniformExpressionCacheRequests)
	{
		if (!IsWaitingForRenderingThreadShaderMap(*MaterialProxy))
		{
			return true;
		}
	}

	return false;
}

#if WITH_EDITOR
TSet<FMaterialRenderProxy*> FMaterialRenderProxy::MaterialRenderProxyMap;
FCriticalSection FMaterialRenderProxy::MaterialRenderProxyMapLock;
#endif // WITH_EDITOR
#if WITH_EDITOR || WITH_ODSC
std::atomic<uint32> FMaterialRenderProxy::ReleasedUniformBufferSerialNumber { 0u };
#endif
TSet<FMaterialRenderProxy*> FMaterialRenderProxy::DeferredUniformExpressionCacheRequests;
UE::FMutex FMaterialRenderProxy::DeferredUniformExpressionCacheRequestsMutex;

/*-----------------------------------------------------------------------------
	FColoredMaterialRenderProxy
-----------------------------------------------------------------------------*/

FColoredMaterialRenderProxy::FColoredMaterialRenderProxy(const FMaterialRenderProxy* InParent, const FLinearColor& InColor, FName InColorParamName)
	: FMaterialRenderProxy(InParent ? InParent->GetMaterialName() : TEXT("FColoredMaterialRenderProxy"))
	, Parent(InParent)
	, Color(InColor)
	, ColorParamName(InColorParamName)
{
}

const FMaterial* FColoredMaterialRenderProxy::GetMaterialNoFallback(ERHIFeatureLevel::Type InFeatureLevel) const
{
	return Parent->GetMaterialNoFallback(InFeatureLevel);
}

bool FColoredMaterialRenderProxy::IsAwaitingRenderingThreadShaderMap(ERHIFeatureLevel::Type InFeatureLevel) const
{
	return Parent->IsAwaitingRenderingThreadShaderMap(InFeatureLevel);
}

const FMaterialRenderProxy* FColoredMaterialRenderProxy::GetFallback(ERHIFeatureLevel::Type InFeatureLevel) const
{
	return Parent->GetFallback(InFeatureLevel);
}

bool FColoredMaterialRenderProxy::GetParameterValue(EMaterialParameterType Type, const FHashedMaterialParameterInfo& ParameterInfo, FMaterialParameterValue& OutValue, const FMaterialRenderContext& Context) const
{
	if (Type == EMaterialParameterType::Vector && ParameterInfo.Name == ColorParamName)
	{
		OutValue = Color;
		return true;
	}
	else
	{
		return Parent->GetParameterValue(Type, ParameterInfo, OutValue, Context);
	}
}

/*-----------------------------------------------------------------------------
	FColoredTexturedMaterialRenderProxy
-----------------------------------------------------------------------------*/

FColoredTexturedMaterialRenderProxy::FColoredTexturedMaterialRenderProxy(const FMaterialRenderProxy* InParent, const FLinearColor& InColor, FName InColorParamName, const UTexture* InTexture, FName InTextureParamName)
	: FColoredMaterialRenderProxy(InParent, InColor, InColorParamName)
	, Texture(InTexture)
	, TextureParamName(InTextureParamName)
{
}

bool FColoredTexturedMaterialRenderProxy::GetParameterValue(EMaterialParameterType Type, const FHashedMaterialParameterInfo& ParameterInfo, FMaterialParameterValue& OutValue, const FMaterialRenderContext& Context) const
{
	if (Type == EMaterialParameterType::Texture && ParameterInfo.Name == TextureParamName)
	{
		OutValue = Texture;
		return true;
	}
	else
	{
		if (Type == EMaterialParameterType::Scalar && ParameterInfo.Name == UVChannelParamName)
		{
			OutValue = UVChannel;
			return true;
		}
		else
		{
			// Call base class to make sure we override the color parameter if needed
			return FColoredMaterialRenderProxy::GetParameterValue(Type, ParameterInfo, OutValue, Context);
		}
	}
}

/*-----------------------------------------------------------------------------
	FOverrideSelectionColorMaterialRenderProxy
-----------------------------------------------------------------------------*/

FOverrideSelectionColorMaterialRenderProxy::FOverrideSelectionColorMaterialRenderProxy(const FMaterialRenderProxy* InParent, const FLinearColor& InSelectionColor)
	: FMaterialRenderProxy(InParent ? InParent->GetMaterialName() : TEXT("FOverrideSelectionColorMaterialRenderProxy"))
	, Parent(InParent)
	, SelectionColor(FLinearColor(InSelectionColor.R, InSelectionColor.G, InSelectionColor.B, 1))
{
}

const FMaterial* FOverrideSelectionColorMaterialRenderProxy::GetMaterialNoFallback(ERHIFeatureLevel::Type InFeatureLevel) const
{
	return Parent->GetMaterialNoFallback(InFeatureLevel);
}

bool FOverrideSelectionColorMaterialRenderProxy::IsAwaitingRenderingThreadShaderMap(ERHIFeatureLevel::Type InFeatureLevel) const
{
	return Parent->IsAwaitingRenderingThreadShaderMap(InFeatureLevel);
}

const FMaterialRenderProxy* FOverrideSelectionColorMaterialRenderProxy::GetFallback(ERHIFeatureLevel::Type InFeatureLevel) const
{
	return Parent->GetFallback(InFeatureLevel);
}

bool FOverrideSelectionColorMaterialRenderProxy::GetParameterValue(EMaterialParameterType Type, const FHashedMaterialParameterInfo& ParameterInfo, FMaterialParameterValue& OutValue, const FMaterialRenderContext& Context) const
{
	if (Type == EMaterialParameterType::Vector && ParameterInfo.Name == FName(NAME_SelectionColor))
	{
		OutValue = SelectionColor;
		return true;
	}
	else
	{
		return Parent->GetParameterValue(Type, ParameterInfo, OutValue, Context);
	}
}

/*-----------------------------------------------------------------------------
	FLightingDensityMaterialRenderProxy
-----------------------------------------------------------------------------*/

FLightingDensityMaterialRenderProxy::FLightingDensityMaterialRenderProxy(const FMaterialRenderProxy* InParent, const FLinearColor& InColor, const FVector2D& InLightmapResolution)
	: FColoredMaterialRenderProxy(InParent, InColor)
	, LightmapResolution(InLightmapResolution)
{
}

static FName NAME_LightmapRes = FName("LightmapRes");

bool FLightingDensityMaterialRenderProxy::GetParameterValue(EMaterialParameterType Type, const FHashedMaterialParameterInfo& ParameterInfo, FMaterialParameterValue& OutValue, const FMaterialRenderContext& Context) const
{
	if (Type == EMaterialParameterType::Vector && ParameterInfo.Name == NAME_LightmapRes)
	{
		OutValue = FLinearColor(LightmapResolution.X, LightmapResolution.Y, 0.0f, 0.0f);
		return true;
	}
	return FColoredMaterialRenderProxy::GetParameterValue(Type, ParameterInfo, OutValue, Context);
}

