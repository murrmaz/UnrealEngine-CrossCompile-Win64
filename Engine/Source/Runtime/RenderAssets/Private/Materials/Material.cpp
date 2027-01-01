// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

/*=============================================================================
	Material.cpp: UMaterial implementation.
=============================================================================*/

#include "Materials/Material.h"

#include "Async/SharedLock.h"
#include "Async/UniqueLock.h"
#include "DataDrivenShaderPlatformInfo.h"
#include "Engine/SpecularProfile.h"
#include "Engine/SubsurfaceProfile.h"
#include "Engine/Texture.h"
#include "MaterialCachedData.h"
#include "MaterialDomain.h"
#include "Materials/IMaterialBuildHost.h"
#include "Materials/IMaterialCookHost.h"
#include "Materials/IMaterialEditorOnlyDataHost.h"
#include "Materials/IMaterialHost.h"
#include "Materials/MaterialDefaultPaths.h"
#include "Materials/MaterialInstance.h"
#include "Materials/MaterialInstanceDynamic.h"
#include "Materials/MaterialInstanceSupport.h"
#include "Materials/MaterialInterfaceEditorEvents.h"
#include "Materials/MaterialInterfaceExtension.h"
#include "Materials/MaterialParameterCollection.h"
#include "Materials/MaterialRenderProxy.h"
#include "Materials/MaterialSharedInternal.h"
#include "MaterialShaderQualitySettings.h"
#include "MaterialShaderType.h"
#include "MaterialShared.h"
#include "Misc/ConfigCacheIni.h"
#include "Misc/PackageName.h"
#include "Misc/PackagePath.h"
#include "Misc/ScopeExit.h"
#include "PipelineStateCache.h"
#include "ProfilingDebugging/LoadTimeTracker.h"
#include "PSOPrecacheEnabled.h"
#include "RenderingAvailable.h"
#include "RenderingThread.h"
#include "RenderUtils.h"
#include "ShaderCodeLibrary.h"
#include "ShaderLibrary/IShaderLibraryCookHost.h"
#include "ShaderPlatformQualitySettings.h"
#include "Stats/StatsMisc.h"
#include "Stats/StatsTrace.h"
#include "UObject/AssetRegistryTagsContext.h"
#include "UObject/EditorObjectVersion.h"
#include "UObject/FortniteMainBranchObjectVersion.h"
#include "UObject/FortniteReleaseBranchCustomObjectVersion.h"
#include "UObject/LinkerLoad.h"
#include "UObject/ObjectSaveContext.h"
#include "UObject/Package.h"
#include "UObject/ReleaseObjectVersion.h"
#include "UObject/UE5MainStreamObjectVersion.h"
#include "UObject/UE5ReleaseStreamObjectVersion.h"
#include "UObject/UObjectAnnotation.h"
#include "UObject/UObjectIterator.h"

#if WITH_EDITORONLY_DATA
#include "Materials/MaterialFunctionInterface.h"
#endif

#if WITH_EDITOR
#include "Cooker/CookEvents.h"
#include "Interfaces/ITargetPlatform.h"
#endif

#include UE_INLINE_GENERATED_CPP_BY_NAME(Material)

#if WITH_EDITORONLY_DATA
UMaterialEditorOnlyData* UMaterial::GetEditorOnlyData()
{
	return UE::Materials::GetMaterialEditorOnlyDataHost().GetMaterialEditorOnlyData(*this);
}

const UMaterialEditorOnlyData* UMaterial::GetEditorOnlyData() const
{
	return UE::Materials::GetMaterialEditorOnlyDataHost().GetMaterialEditorOnlyData(*this);
}
#endif // WITH_EDITORONLY_DATA

#define LOCTEXT_NAMESPACE "Material"

static TAutoConsoleVariable<bool> CVarMaterialsDuplicateVerbatim(
	TEXT("r.MaterialsDuplicateVerbatim"),
	false,
	TEXT("When enabled, when a material or material function is duplicated, it will not change StateId (which influences DDC keys) pre-emptively.\n")
	TEXT("Default: false"),
	ECVF_Default);

TAutoConsoleVariable<bool> CVarMaterialAutoEnableNaniteAssemblyUsage(
	TEXT("r.Material.AutoEnableNaniteAssemblyUsage"),
	true,
	TEXT("When enabled (and Nanite Assemblies are supported by the project), materials and material instances saved before the Nanite Assemblies usage flag existed\n")
	TEXT("will automatically enable that usage flag on load if their Nanite usage flag is enabled.\n")
	TEXT("Default: true"),
	ECVF_ReadOnly);

static TAutoConsoleVariable<bool> CVarMaterialLogErrorOnFailure(
	TEXT("r.MaterialLogErrorOnFailure"),
	false,
	TEXT("When enabled, when a material fails to translate it will issue an Error instead of a Warning.\n")
	TEXT("Default: false"),
	ECVF_RenderThreadSafe);

static TAutoConsoleVariable<bool> CVarMaterialInstanceLogErrorOnFailure(
	TEXT("r.MaterialInstanceLogErrorOnFailure"),
	false,
	TEXT("When enabled, when a material instance fails to translate it will issue an Error instead of a Warning.\n")
	TEXT("Default: false"),
	ECVF_RenderThreadSafe);

bool ShouldMaterialLogErrorOnFailure()
{
	return CVarMaterialLogErrorOnFailure.GetValueOnAnyThread();
}

bool ShouldMaterialInstanceLogErrorOnFailure()
{
	return CVarMaterialInstanceLogErrorOnFailure.GetValueOnAnyThread();
}

#if WITH_EDITOR
static FUObjectAnnotationSparse<FMaterialsWithDirtyUsageFlags, true> GMaterialsWithDirtyUsageFlags;
#endif

namespace MaterialImpl
{
	// Filtered list of properties that we follow on mobile platforms.
	struct FMobileProperty
	{
		EMaterialProperty Property;
		EShaderFrequency Frequency;
	};
	static constexpr FMobileProperty GMobileRelevantMaterialProperties[] =
	{
		{ MP_WorldPositionOffset, SF_Vertex },
		{ MP_EmissiveColor, SF_Pixel },
		{ MP_BaseColor, SF_Pixel },
		{ MP_Normal, SF_Pixel },
		{ MP_OpacityMask, SF_Pixel },
	};
}

FMaterialResource::FMaterialResource()
	: FMaterial()
	, Material(nullptr)
	, MaterialInstance(nullptr)
{
}

FMaterialResource::~FMaterialResource()
{
}

#if WITH_EDITOR
int32 FMaterialResource::CompilePropertyAndSetMaterialProperty(EMaterialProperty Property, FMaterialCompiler* Compiler, EShaderFrequency OverrideShaderFrequency, bool bUsePreviousFrameTime) const
{
	return UE::Materials::GetMaterialBuildHost().FMaterialResource_CompilePropertyAndSetMaterialProperty(*this, Property, Compiler, OverrideShaderFrequency, bUsePreviousFrameTime);
}

int32 FMaterialResource::CompileCustomAttribute(const FGuid& AttributeID, FMaterialCompiler* Compiler) const
{
	return UE::Materials::GetMaterialBuildHost().FMaterialResource_CompileCustomAttribute(*this, AttributeID, Compiler);
}

void FMaterialResource::GatherCustomOutputExpressions(TArray<UMaterialExpressionCustomOutput*>& OutCustomOutputs) const
{
	UE::Materials::GetMaterialEditorOnlyDataHost().GatherCustomOutputExpressions(*Material, OutCustomOutputs);
}

void FMaterialResource::GatherExpressionsForCustomInterpolators(TArray<UMaterialExpression*>& OutExpressions) const
{
	UE::Materials::GetMaterialBuildHost().FMaterialResource_GatherExpressionsForCustomInterpolators(*this, OutExpressions);
}

void FMaterialResource::BeginAllowCachingStaticParameterValues()
{
	if (MaterialInstance)
	{
		MaterialInstance->BeginAllowCachingStaticParameterValues();
	}
}

void FMaterialResource::EndAllowCachingStaticParameterValues()
{
	if (MaterialInstance)
	{
		MaterialInstance->EndAllowCachingStaticParameterValues();
	}
}
#endif // WITH_EDITOR

void FMaterialResource::BuildShaderMapIdOverride(const FBuildShaderMapIdArgs& Args) const
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FMaterialResource::BuildShaderMapIdOverride);

	FMaterial::BuildShaderMapIdOverride(Args);
#if WITH_EDITOR
	FMaterialShaderMapId& OutId = *Args.OutId;
	const FMaterialCachedExpressionData& CachedData = GetCachedExpressionData();
	CachedData.AppendReferencedFunctionIdsTo(OutId.ReferencedFunctions);
	CachedData.AppendReferencedParameterCollectionIdsTo(OutId.ReferencedParameterCollections);

	OutId.ExternalCodeReferencesHash = CachedData.GetExternalCodeReferencesHash();
	OutId.TextureReferencesHash += Material->GetForceRecompileTextureIdsHash();

	if (MaterialInstance)
	{
		OutId.BasePropertyOverridesHash = MaterialInstance->GetBasePropertyOverridesHash();

		FStaticParameterSet CompositedStaticParameters;
		MaterialInstance->GetStaticParameterValues(CompositedStaticParameters);
		if (OutId.bUsingNewHLSLGenerator)
		{
			Material->GetPartial<FMaterialInterfaceEditorEvents>().RemoveForcedDynamicStaticSwitches(CompositedStaticParameters, Args.Platform);
		}
		OutId.UpdateFromParameterSet(CompositedStaticParameters);

		// Each palette entry is a case of the dispatch code, so what identifies its code is part of the id.
		if (!CompositedStaticParameters.MaterialLayerPalette.IsEmpty())
		{
			UE::Materials::GetMaterialBuildHost().AppendMaterialLayerPaletteToShaderMapId(CompositedStaticParameters.MaterialLayerPalette, OutId);
		}
	}
	else
	{
		FStaticParameterSet CompositedStaticParameters;
		Material->GetStaticParameterValues(CompositedStaticParameters);
		if (OutId.bUsingNewHLSLGenerator)
		{
			Material->GetPartial<FMaterialInterfaceEditorEvents>().RemoveForcedDynamicStaticSwitches(CompositedStaticParameters, Args.Platform);
		}
		OutId.UpdateFromParameterSet(CompositedStaticParameters);
	}
#endif // WITH_EDITOR
}

#if WITH_EDITORONLY_DATA
void FMaterialResource::GetStaticParameterSet(FStaticParameterSet& OutSet) const
{
	FMaterial::GetStaticParameterSet(OutSet);

	// Get the set from instance
	if (MaterialInstance)
	{
		MaterialInstance->GetStaticParameterValues(OutSet);
	}
	else
	{
		Material->GetStaticParameterValues(OutSet);
	}
}
#endif // WITH_EDITORONLY_DATA


/**
 * A resource which represents the default instance of a UMaterial to the renderer.
 * Note that default parameter values are stored in the FMaterialUniformExpressionXxxParameter objects now.
 * This resource is only responsible for the selection color.
 */
class FDefaultMaterialInstance : public FMaterialRenderProxy
{
public:

	/**
	 * Called from the game thread to destroy the material instance on the rendering thread.
	 */
	void GameThread_Destroy()
	{
		FDefaultMaterialInstance* Resource = this;
		ENQUEUE_RENDER_COMMAND(FDestroyDefaultMaterialInstanceCommand)(
			[Resource](FRHICommandList& RHICmdList)
		{
			delete Resource;
		});
	}

	virtual void StartCacheUniformExpressions() const override
	{
		Material->StartCacheUniformExpressions();
	}

	virtual void FinishCacheUniformExpressions() const override
	{
		Material->FinishCacheUniformExpressions();
	}

	virtual const FMaterialRenderProxy* GetFallback(ERHIFeatureLevel::Type InFeatureLevel) const override
	{
		const FMaterialRenderProxy* Fallback = &GetFallbackRenderProxy();
		if (Fallback == this)
		{ 
			// If we are the default material, must not try to fall back to the default material in an error state as that will be infinite recursion
			return nullptr;
		}
		return Fallback;
	}

	virtual const FMaterial* GetMaterialNoFallback(ERHIFeatureLevel::Type InFeatureLevel) const override
	{
		checkSlow(IsInParallelRenderingThread());
		const FMaterial* MaterialResource = Material->GetMaterialResource(GetFeatureLevelShaderPlatform_Checked(InFeatureLevel));
		if (MaterialResource && MaterialResource->GetRenderingThreadShaderMap())
		{
			return MaterialResource;
		}
		return nullptr;
	}

	virtual bool IsAwaitingRenderingThreadShaderMap(ERHIFeatureLevel::Type InFeatureLevel) const override
	{
		checkSlow(IsInParallelRenderingThread());
		const FMaterial* MaterialResource = Material->GetMaterialResource(GetFeatureLevelShaderPlatform_Checked(InFeatureLevel));
		return MaterialResource && !MaterialResource->IsRenderingThreadShaderMapAssigned();
	}

	virtual UMaterialInterface* GetMaterialInterface() const override
	{
		return Material;
	}

	virtual bool GetParameterValue(EMaterialParameterType Type, const FHashedMaterialParameterInfo& ParameterInfo, FMaterialParameterValue& OutValue, const FMaterialRenderContext& Context) const override
	{
		const FMaterialResource* MaterialResource = Material->GetMaterialResource(Context.Material.GetShaderPlatform());
		if (MaterialResource && MaterialResource->GetRenderingThreadShaderMap())
		{
			if (Type == EMaterialParameterType::Scalar)
			{
				float ProfileId = 0.0f;
				if (GetProfileIdByParameterName(ParameterInfo, ProfileId))
				{
					OutValue = ProfileId;
					return true;
				}
			}
			else if (Type == EMaterialParameterType::ToonProfile)
			{
				for (uint32 It = 0, Count = NumToonProfileRT(); It < Count; ++It)
				{
					if (ParameterInfo.Name == GetToonProfileParameterNameRT(It)) // SUBSTRATE_TODO optimise using a hash/guid instead of string comparison
					{
						// ToonProfile has no override from a base Material, so we directly get the profile for the current index when the parameter name matches.
						OutValue = GetToonProfileRT(It).GetProfileId();
						return true;
					}
				}
			}

			return false;
		}
		else
		{
			return GetFallbackRenderProxy().GetParameterValue(Type, ParameterInfo, OutValue, Context);
		}
	}

	// FRenderResource interface.
	virtual FString GetFriendlyName() const override { return Material->GetName(); }

	// Constructor.
	FDefaultMaterialInstance(UMaterial* InMaterial)
		: FMaterialRenderProxy(GetPathNameSafe(InMaterial))
		, Material(InMaterial)
	{}

private:

	/** Get the fallback material. */
	FMaterialRenderProxy& GetFallbackRenderProxy() const
	{
		return *(UMaterial::GetDefaultMaterial(Material->MaterialDomain)->GetRenderProxy());
	}

	UMaterial* Material;
};

#if WITH_EDITOR
static bool GAllowCompilationInPostLoad=true;
#else
#define GAllowCompilationInPostLoad true
#endif

void UMaterial::ForceNoCompilationInPostLoad(bool bForceNoCompilation)
{
#if WITH_EDITOR
	GAllowCompilationInPostLoad = !bForceNoCompilation;
#endif
}


static UMaterial* GDefaultMaterials[MD_MAX] = {0};
static bool       GDefaultMaterialsInitialized[MD_MAX] = {false};

//@todo - get a real MD_Volume default material (volume uses the surface default)
static FString GetDefaultMaterialPath(int32 Domain)
{
	return UE::Materials::ResolveDefaultMaterialPath((EMaterialDomain)Domain);
}

// Need to know if the default materials have been initialized in case dynamic shader preloading is enabled,
// we don't want to kick preload shader jobs since they can call GetDefaultMaterial and causing a crash in InitDefaultMaterials.
static bool bDefaultMaterialInitialized = false;
static bool bDefaultMaterialInitializationStarted = false;

bool UMaterialInterface::IsDefaultMaterialInitialized()
{
	return bDefaultMaterialInitialized;
}

UMaterial* TryResolveDefaultMaterial(int32 Domain)
{
	const FString ResolvedPath = GetDefaultMaterialPath(Domain);
	return ResolvedPath.IsEmpty() ? nullptr : FindObject<UMaterial>(nullptr, *ResolvedPath);
}

// We can save time if instead of blocking after compilation of each synchronous material we block after scheduling all of them
bool GPoolSpecialMaterialsCompileJobs = true;
RENDERASSETS_API bool PoolSpecialMaterialsCompileJobs()
{
	return GPoolSpecialMaterialsCompileJobs;
}

namespace MaterialImpl
{
	void ConditionalFinishInitialization(int32 Domain)
	{
		if (!bDefaultMaterialInitialized)
		{
			SCOPED_BOOT_TIMING("UMaterialInterface::InitDefaultMaterials");

			if (!GDefaultMaterialsInitialized[Domain])
			{
				const FString ResolvedPath = GetDefaultMaterialPath(Domain);
				GDefaultMaterials[Domain] = ResolvedPath.IsEmpty() ? nullptr : FindObject<UMaterial>(nullptr, *ResolvedPath);
				checkf(GDefaultMaterials[Domain] != nullptr || ResolvedPath.IsEmpty(), TEXT("Cannot load default material [Domain=%s] from path '%s'. Check the default material keys in [%s] in the engine ini."), *MaterialDomainString((EMaterialDomain)Domain), *ResolvedPath, UE::Materials::DefaultMaterialsConfigSection);
				if (GDefaultMaterials[Domain])
				{
					GDefaultMaterials[Domain]->AddToRoot();
				}
				GDefaultMaterialsInitialized[Domain] = true;
			}

			bool bAllDefaultMaterialInitialized = true;
			for (int32 Index = 0; Index < MD_MAX; ++Index)
			{
				bAllDefaultMaterialInitialized &= GDefaultMaterialsInitialized[Index];
			}
	
			if (bAllDefaultMaterialInitialized)
			{
				bDefaultMaterialInitialized = true;

				// Block after scheduling for compilation all (hopefully) default materials.
				// Even if not all of them ended up being post-loaded, block here just out of extra caution
				if (GPoolSpecialMaterialsCompileJobs == true)
				{
					GPoolSpecialMaterialsCompileJobs = false;
					UE::Materials::GetMaterialBuildHost().FinishAllShaderCompilation();
				}

				// Now precache PSOs for MD_Surface default material after the default materials are marked initialize
				// PSO precaching can request default materials so they have to marked as initialized to avoid endless recursion
				if (PipelineStateCache::IsPSOPrecachingEnabled() || IsPSOShaderPreloadingEnabled())
				{
					UMaterialInterface::PrecacheFallbackMaterialPSOs(GDefaultMaterials[MD_Surface]);
				}
			}
		}
	}
}

void UMaterialInterface::InitDefaultMaterials()
{
	// The check for initialization is purely an optimization as initializing
	// the default materials is only done very early in the boot process.
	if (!bDefaultMaterialInitializationStarted)
	{
		SCOPED_BOOT_TIMING("UMaterialInterface::InitDefaultMaterials");
		check(IsInGameThread());
		if (!IsInGameThread())
		{
			return;
		}

		// No default material named (a layer 1 game): record every domain as null once, so later calls read no config.
		// Before the base ini files are loaded the path is empty too; then a later call tries again.
		if (GetDefaultMaterialPath(MD_Surface).IsEmpty())
		{
			if (GConfig && GConfig->IsReadyForUse())
			{
				bDefaultMaterialInitializationStarted = true;
				for (int32 Domain = 0; Domain < MD_MAX; ++Domain)
				{
					GDefaultMaterials[Domain] = nullptr;
					GDefaultMaterialsInitialized[Domain] = true;
				}
				bDefaultMaterialInitialized = true;
				GPoolSpecialMaterialsCompileJobs = false; // nothing to pool: synchronous compiles block as usual
			}
			return;
		}

		// We only do this step once, launch async loading tasks with top priority to fullfill these requests as soon as possible.
		// When done loading, these will call ConditionalFinishInitialization which handles the remaining of the initialization.
		bDefaultMaterialInitializationStarted = true;

		// Explicitly initialize UMaterialInterface and UMaterial CDOs in this order to avoid issues with recursion and
		// async loading depending on initialization order of compiled-in UObjects.
		// i.e. when UE_WITH_CONSTINIT_UOBJECT is set.
		UMaterialInterface::StaticClass()->GetDefaultObject();
		UMaterial::StaticClass()->GetDefaultObject();
		
		for (int32 Domain = 0; Domain < MD_MAX; ++Domain)
		{
			const FString ResolvedPath = GetDefaultMaterialPath(Domain);
			if (ResolvedPath.IsEmpty())
			{
				MaterialImpl::ConditionalFinishInitialization(Domain); // no default for this domain: null
				continue;
			}

			FLoadPackageAsyncOptionalParams Params;
			Params.PackagePriority = MAX_int32;
			Params.CompletionDelegate = MakeUnique<FLoadPackageAsyncDelegate>(FLoadPackageAsyncDelegate::CreateLambda(
				[Domain](const FName& PackageName, UPackage* Package, EAsyncLoadingResult::Type Result)
				{
					MaterialImpl::ConditionalFinishInitialization(Domain);
				}));

			LoadPackageAsync(FPackagePath::FromPackageNameChecked(FTopLevelAssetPath(ResolvedPath).GetPackageName()), MoveTemp(Params));
		}
	}
}

void UMaterialInterface::ReinitializeDefaultMaterials()
{
	check(IsInGameThread());

	for (int32 Domain = 0; Domain < MD_MAX; ++Domain)
	{
		GDefaultMaterials[Domain] = nullptr;
		GDefaultMaterialsInitialized[Domain] = false;
	}
	bDefaultMaterialInitialized = false;
	bDefaultMaterialInitializationStarted = false;

	for (int32 Domain = 0; Domain < MD_MAX; ++Domain)
	{
		UMaterial::GetDefaultMaterial(EMaterialDomain(Domain));
	}
}

#if WITH_EDITOR
// Uniform expressions bind a texture or texture collection only once it has a resource. The layout is unchanged, so buffers update in place.
// A material caches only its own proxy: in the editor UMaterial::RecacheUniformExpressions would also redo every instance.
static UE::RenderCore::FOnRenderingAvailableRegistration GMaterialUniformExpressionsRenderingAvailable(ERenderingAvailablePhase::Dependents, []()
{
	// UMaterial::RecacheUniformExpressions, bypassed below, loads it before caching.
	UMaterial::GetDefaultMaterial(MD_Surface);
	UE::RenderCore::RedoForAllObjects<UMaterialInterface>([](UMaterialInterface& Material)
	{
		if (!Material.IsA<UMaterial>())
		{
			Material.RecacheUniformExpressions(/*bRecreateUniformBuffer*/ false);
		}
		else if (FMaterialRenderProxy* RenderProxy = Material.GetRenderProxy())
		{
			RenderProxy->CacheUniformExpressions_GameThread(/*bRecreateUniformBuffer*/ false);
		}
	});
});
#endif // WITH_EDITOR

void UMaterialInterface::PrecacheDefaultMaterialPSOs()
{
	PrecacheFallbackMaterialPSOs(GDefaultMaterials[MD_Surface]);
}

void UMaterialInterface::PrecacheFallbackMaterialPSOs(UMaterialInterface* MaterialInterface)
{
	UE::Materials::GetMaterialHost().PrecacheFallbackMaterialPSOs(MaterialInterface);
}

void UMaterialInterface::PostCDOContruct()
{
	if (FPlatformProperties::RequiresCookedData())
	{
		UMaterial::StaticClass()->GetDefaultObject();
		UMaterialInterface::InitDefaultMaterials();
	}
}

void UMaterialInterface::PostLoadDefaultMaterials()
{
	LLM_SCOPE(ELLMTag::Materials);

	// Here we prevent this function from being called recursively. Mostly this
	// is an optimization and guarantees that default materials are post loaded
	// in the order material domains are defined. Surface -> deferred decal -> etc.
	static bool bPostLoaded = false;
	static TSet<UMaterialInterface*> OnStack;
	if (!bPostLoaded && OnStack.IsEmpty())
	{
		check(IsInGameThread());
		bPostLoaded = true;

		if (!bDefaultMaterialInitialized)
		{
			TRACE_CPUPROFILER_EVENT_SCOPE(UMaterialInterface::PostLoadDefaultMaterials);

			check(IsInGameThread());
			OnStack.Add(this);
			ON_SCOPE_EXIT { OnStack.Remove(this); };

			for (int32 Domain = 0; Domain < MD_MAX; ++Domain)
			{
				if (GetDefaultMaterialPath(Domain).IsEmpty()) // no default for this domain
				{
					continue;
				}

				UMaterial* Material = TryResolveDefaultMaterial(Domain);
				if (OnStack.Contains(Material))
				{
					// We obviously can't sync load ourselves while we're in our own postload function.
					// Our own domain is left to the completion delegate from InitDefaultMaterials, which only runs once this
					// package completes. Another material can post load before that happens, for example when a
					// ConstructorHelpers load during ProcessNewlyLoadedUObjects flushes the default materials, so leave this
					// pass available: the next material to post load resolves the domain synchronously through
					// GetDefaultMaterial instead of asserting in AssertDefaultMaterialsPostLoaded. Re-entry while this pass
					// is still running stays blocked through OnStack.
					bPostLoaded = false;
					continue;
				}

				// This will forceload the object if it hasn't already been loaded.
				// Sync loading from inside PostLoad is supported by the loader.
				Material = UMaterial::GetDefaultMaterial((EMaterialDomain)Domain);
				check(Material);
				if (Material)
				{
					// The only reason these would fail is if there is a recursive loads.. (i.e. a material trying to load and postload itself indirectly since we already handle the direct case)
					check(!Material->HasAnyFlags(RF_NeedLoad));
					check(!Material->HasAnyFlags(RF_NeedPostLoad));
				}
			}
		}
	}
}

// Domains initialized as null have no default and are skipped. Runs on material instance PostLoad: no config reads.
void UMaterialInterface::AssertDefaultMaterialsExist()
{
	for (int32 Domain = 0; Domain < MD_MAX; ++Domain)
	{
		check(GDefaultMaterials[Domain] != NULL || GDefaultMaterialsInitialized[Domain]);
	}
}

void UMaterialInterface::AssertDefaultMaterialsPostLoaded()
{
	for (int32 Domain = 0; Domain < MD_MAX; ++Domain)
	{
		if (GDefaultMaterials[Domain] == nullptr && GDefaultMaterialsInitialized[Domain])
		{
			continue;
		}
		check(GDefaultMaterials[Domain] != NULL);
		check(!GDefaultMaterials[Domain]->HasAnyFlags(RF_NeedPostLoad));
	}
}

static TAutoConsoleVariable<int32> CVarDiscardUnusedQualityLevels(
	TEXT("r.DiscardUnusedQuality"),
	0,
	TEXT("Whether to keep or discard unused quality level shadermaps in memory.\n")
	TEXT("0: keep all quality levels in memory. (default)\n")
	TEXT("1: Discard unused quality levels on load."),
	ECVF_ReadOnly);



namespace UE::MaterialInterface::Private
{

void SerializeInlineShaderMaps(
	FArchive& Ar,
	TArray<FMaterialResource>& OutLoadedResources,
	const FName& SerializingAsset
)
{
	LLM_SCOPE(ELLMTag::Shaders);
	SCOPED_LOADTIMER(SerializeInlineShaderMaps);

	Ar.UsingCustomVersion(FEditorObjectVersion::GUID);
	Ar.UsingCustomVersion(FReleaseObjectVersion::GUID);

	if (Ar.IsSaving())
	{
		int32 NumResourcesToSave = 0;
		Ar << NumResourcesToSave;
	}
	else if (Ar.IsLoading())
	{
		int32 NumLoadedResources = 0;
		Ar << NumLoadedResources;

		if (NumLoadedResources > 0)
		{
			ERHIFeatureLevel::Type FeatureLevel = ERHIFeatureLevel::Num;
			EMaterialQualityLevel::Type QualityLevel = EMaterialQualityLevel::Num;
			OutLoadedResources.Empty(NumLoadedResources);
			FMaterialResourceProxyReader ResourceAr(Ar, FeatureLevel, QualityLevel);
			for (int32 ResourceIndex = 0; ResourceIndex < NumLoadedResources; ++ResourceIndex)
			{
				FMaterialResource& LoadedResource = OutLoadedResources[OutLoadedResources.AddDefaulted()];
				LoadedResource.SerializeInlineShaderMap(ResourceAr, SerializingAsset);
			}
		}
	}
}

} // namespace UE::MaterialInterface::Private

void ProcessSerializedInlineShaderMaps(UMaterialInterface* Owner, TArray<FMaterialResource>& LoadedResources, TArray<FMaterialResource*>& OutMaterialResourcesLoaded)
{
	LLM_SCOPE(ELLMTag::Shaders);
	check(IsInGameThread());

	if (LoadedResources.Num() == 0)
	{
		// Nothing to process
		return;
	}
	UMaterialInstance* OwnerMaterialInstance = Cast<UMaterialInstance>(Owner);
	UMaterial* OwnerMaterial = nullptr;
	if (OwnerMaterialInstance)
	{
		OwnerMaterial = OwnerMaterialInstance->GetBaseMaterial();
	}
	else
	{
		OwnerMaterial = CastChecked<UMaterial>(Owner);
	}

#if WITH_EDITORONLY_DATA
	const bool bLoadingCooked = FPlatformProperties::RequiresCookedData() || Owner->GetOutermost()->bIsCookedForEditor;
#else
	const bool bLoadingCooked = FPlatformProperties::RequiresCookedData();
#endif
	for (FMaterialResource& Resource : LoadedResources)
	{
		Resource.RegisterInlineShaderMap(bLoadingCooked);
	}

	bool bDiscardUnusedQualityLevels = CVarDiscardUnusedQualityLevels.GetValueOnAnyThread() != 0;
#if WITH_RUNTIME_FEATURE_LEVEL_SWITCH
	// RFLS needs shader maps for all quality levels ready to go for a feature level switch.
	if (AllowRuntimeFeatureLevelSwitch())
	{
		bDiscardUnusedQualityLevels = false;
	}
#endif
	const EMaterialQualityLevel::Type ActiveQualityLevel = GetCachedMaterialQualityLevel();

	for (int32 ResourceIndex = 0; ResourceIndex < LoadedResources.Num(); ResourceIndex++)
	{
		FMaterialResource& LoadedResource = LoadedResources[ResourceIndex];
		FMaterialShaderMap* LoadedShaderMap = LoadedResource.GetGameThreadShaderMap();

		if (LoadedShaderMap && LoadedShaderMap->GetShaderPlatform() == GMaxRHIShaderPlatform)
		{
			const EMaterialQualityLevel::Type LoadedQualityLevel = LoadedShaderMap->GetShaderMapId().QualityLevel;
			const ERHIFeatureLevel::Type LoadedFeatureLevel = LoadedShaderMap->GetShaderMapId().FeatureLevel;
			// Editor preview can remap a feature level while cooked materials still load native shader maps.
			// Resources are matched by shader platform, so the native map cannot replace a preview map.
			check(GIsEditor || GShaderPlatformForFeatureLevel[LoadedFeatureLevel] == GMaxRHIShaderPlatform);

			bool bIncludeShaderMap = true;
			if (bDiscardUnusedQualityLevels)
			{
				// Only include shader map if QL matches, or doesn't depend on QL
				bIncludeShaderMap = (LoadedQualityLevel == ActiveQualityLevel) || (LoadedQualityLevel == EMaterialQualityLevel::Num);
			}

			if (bIncludeShaderMap)
			{
#if WITH_ODSC
				// Check if already have something from ODSC so that we avoid using this shadermap for a few frames and making the request to replace it by something we already have
				// If some permutations are missing, we will still perform additional requests
				if (UE::Materials::GetMaterialHost().IsODSCActive())
				{
					FMaterialShaderMap* ExistingShaderMap = UE::Materials::GetMaterialHost().FindODSCMaterialShaderMap(Owner->GetPathName(), LoadedShaderMap->GetShaderMapId());
					if (ExistingShaderMap)
					{
						LoadedShaderMap = ExistingShaderMap;
					}
				}
#endif

				FMaterialResource* CurrentResource = FindOrCreateMaterialResource(OutMaterialResourcesLoaded, OwnerMaterial, OwnerMaterialInstance, LoadedShaderMap->GetShaderPlatform(), LoadedQualityLevel);
				CurrentResource->SetInlineShaderMap(LoadedShaderMap);
			}
		}
#if WITH_RUNTIME_FEATURE_LEVEL_SWITCH
		else if (AllowRuntimeFeatureLevelSwitch()
			&& LoadedShaderMap
			&& LoadedShaderMap->GetShaderPlatform() == GShaderPlatformForFeatureLevel[ERHIFeatureLevel::ES3_1])
		{
			const EMaterialQualityLevel::Type LoadedQualityLevel = LoadedShaderMap->GetShaderMapId().QualityLevel;
			FMaterialResource* QualityResource = FindOrCreateMaterialResource(OutMaterialResourcesLoaded, OwnerMaterial, OwnerMaterialInstance, LoadedShaderMap->GetShaderPlatform(), LoadedQualityLevel);
			QualityResource->SetInlineShaderMap(LoadedShaderMap);

			if (LoadedQualityLevel != EMaterialQualityLevel::Num)
			{
				FMaterialResource* FallbackResource = FindOrCreateMaterialResource(OutMaterialResourcesLoaded, OwnerMaterial, OwnerMaterialInstance, LoadedShaderMap->GetShaderPlatform(), EMaterialQualityLevel::Num);
				if (FallbackResource->GetGameThreadShaderMap() == nullptr)
				{
					FallbackResource->SetInlineShaderMap(LoadedShaderMap);
				}
			}
		}
#endif // WITH_RUNTIME_FEATURE_LEVEL_SWITCH
	}
}

#if WITH_RUNTIME_FEATURE_LEVEL_SWITCH
void FinalizeRuntimeFeatureLevelSwitchInlineShaderMaps(const TArray<FMaterialResource*>& MaterialResources)
{
	if (!AllowRuntimeFeatureLevelSwitch())
	{
		return;
	}

	for (FMaterialResource* Resource : MaterialResources)
	{
		if (Resource
			&& Resource->GetGameThreadShaderMap()
			&& !Resource->IsGameThreadShaderMapComplete())
		{
			Resource->TryUpdateInlineShaderMapIsComplete();
		}
	}
}
#endif

// Deprecated in 5.7
extern FMaterialResource* FindMaterialResource(const TArray<FMaterialResource*>& MaterialResources, ERHIFeatureLevel::Type InFeatureLevel, EMaterialQualityLevel::Type QualityLevel, bool bAllowDefaultQuality)
{
	return FindMaterialResource(const_cast<TArray<FMaterialResource*>&>(MaterialResources), GetFeatureLevelShaderPlatform_Checked(InFeatureLevel), QualityLevel, bAllowDefaultQuality);
}

// Deprecated in 5.7
FMaterialResource* FindMaterialResource(TArray<FMaterialResource*>& MaterialResources, ERHIFeatureLevel::Type InFeatureLevel, EMaterialQualityLevel::Type QualityLevel, bool bAllowDefaultQuality)
{
	return FindMaterialResource(const_cast<TArray<FMaterialResource*>&>(MaterialResources), GetFeatureLevelShaderPlatform_Checked(InFeatureLevel), QualityLevel, bAllowDefaultQuality);
}

FMaterialResource* FindMaterialResource(const TArray<FMaterialResource*>& MaterialResources, EShaderPlatform InShaderPlatform, EMaterialQualityLevel::Type QualityLevel, bool bAllowDefaultQuality)
{
	return FindMaterialResource(const_cast<TArray<FMaterialResource*>&>(MaterialResources), InShaderPlatform, QualityLevel, bAllowDefaultQuality);
}

FMaterialResource* FindMaterialResource(TArray<FMaterialResource*>& MaterialResources, EShaderPlatform InShaderPlatform, EMaterialQualityLevel::Type QualityLevel, bool bAllowDefaultQuality)
{
	FMaterialResource* DefaultResource = nullptr;
	for (int32 ResourceIndex = 0, NumMaterialResources = MaterialResources.Num(); ResourceIndex < NumMaterialResources; ++ResourceIndex)
	{
		FMaterialResource* CurrentResource = MaterialResources[ResourceIndex];
		if (CurrentResource->GetShaderPlatform() == InShaderPlatform)
		{
			const EMaterialQualityLevel::Type CurrentQualityLevel = CurrentResource->GetQualityLevel();
			if (CurrentQualityLevel == QualityLevel)
			{
				// exact match
				return CurrentResource;
			}
			else if (bAllowDefaultQuality && CurrentQualityLevel == EMaterialQualityLevel::Num)
			{
				// return the default resource, if we don't find a resource for the requested quality level
				DefaultResource = CurrentResource;
			}
		}
	}
	return DefaultResource;
}

// Deprecated in 5.7
FMaterialResource* FindOrCreateMaterialResource(TArray<FMaterialResource*>& MaterialResources,
	UMaterial* OwnerMaterial,
	UMaterialInstance* OwnerMaterialInstance,
	ERHIFeatureLevel::Type InFeatureLevel,
	EMaterialQualityLevel::Type InQualityLevel)
{
	return FindOrCreateMaterialResource(MaterialResources, OwnerMaterial, OwnerMaterialInstance, GetFeatureLevelShaderPlatform_Checked(InFeatureLevel), InQualityLevel);
}

FMaterialResource* FindOrCreateMaterialResource(TArray<FMaterialResource*>& MaterialResources,
	UMaterial* OwnerMaterial,
	UMaterialInstance* OwnerMaterialInstance,
	EShaderPlatform InShaderPlatform,
	EMaterialQualityLevel::Type InQualityLevel)
{
	check(OwnerMaterial);

	EMaterialQualityLevel::Type QualityLevelForResource = InQualityLevel;
	if (InQualityLevel != EMaterialQualityLevel::Num)
	{
		// See if we have an explicit resource for the requested quality
		TArray<bool, TInlineAllocator<EMaterialQualityLevel::Num>> QualityLevelsUsed;
		if (OwnerMaterialInstance)
		{
			OwnerMaterialInstance->GetQualityLevelUsage(QualityLevelsUsed, InShaderPlatform);
		}
		else
		{
			OwnerMaterial->GetQualityLevelUsage(QualityLevelsUsed, InShaderPlatform);
		}
		if (!QualityLevelsUsed[InQualityLevel])
		{
			// No explicit resource, just use the default
			QualityLevelForResource = EMaterialQualityLevel::Num;
		}
	}

	FMaterialResource* CurrentResource = FindMaterialResource(MaterialResources, InShaderPlatform, QualityLevelForResource, false);
	if (!CurrentResource)
	{
		CurrentResource = OwnerMaterialInstance ? OwnerMaterialInstance->AllocatePermutationResource() : OwnerMaterial->AllocateResource();
		CurrentResource->SetMaterial(OwnerMaterial, OwnerMaterialInstance, InShaderPlatform, QualityLevelForResource);
		MaterialResources.Add(CurrentResource);
	}
	else
	{
		// Make sure the resource we found still has the correct owner
		// This needs to be updated for various complicated reasons...
		// * Since these pointers are passed to reference collector, the GC may null them out
		// * Landscape does lots of complicated material reparenting under the hood, which can cause these pointers to get stale
		CurrentResource->SetMaterial(OwnerMaterial);
		CurrentResource->SetMaterialInstance(OwnerMaterialInstance);
	}

	return CurrentResource;
}

UMaterial* UMaterial::GetDefaultMaterial(EMaterialDomain Domain)
{
	InitDefaultMaterials();
	check(Domain >= MD_Surface && Domain < MD_MAX);

	if (!GDefaultMaterialsInitialized[Domain])
	{
		const FString ResolvedPath = GetDefaultMaterialPath(Domain);
		if (!ResolvedPath.IsEmpty())
		{
			LoadObject<UMaterial>(nullptr, *ResolvedPath, nullptr, LOAD_DisableDependencyPreloading, nullptr);
		}
		MaterialImpl::ConditionalFinishInitialization(Domain);
	}

	checkf(GDefaultMaterials[Domain] != nullptr, TEXT("No default material is named for [Domain=%s]. Name one in [%s] in the engine ini."), *MaterialDomainString(Domain), UE::Materials::DefaultMaterialsConfigSection);
	UMaterial* Default = GDefaultMaterials[Domain];
	return Default;
}

bool UMaterial::IsDefaultMaterial() const
{
	bool bDefault = false;
	for (int32 Domain = MD_Surface; !bDefault && Domain < MD_MAX; ++Domain)
	{
		bDefault = (this == GDefaultMaterials[Domain]);
	}

	if (!bDefaultMaterialInitialized)
	{
		for (int32 Domain = 0; !bDefault && Domain < MD_MAX; ++Domain)
		{
			bDefault = (this == TryResolveDefaultMaterial(Domain));
		}
	}

	return bDefault;
}

UMaterial::UMaterial()
	: Super()
	, ReleasedByRT(true)
{
	SetInitialValues();
}

UMaterial::UMaterial(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
	, ReleasedByRT(true)
{
	SetInitialValues();
}

UMaterial::UMaterial(FVTableHelper& Helper)
	: Super(Helper)
	, ReleasedByRT(true)
{
	SetInitialValues();
}

void UMaterial::SetInitialValues()
{
	BlendMode = BLEND_Opaque;
	ShadingModel = MSM_DefaultLit;
	ShadingModels = FMaterialShadingModelField(ShadingModel); 
	TranslucencyLightingMode = TLM_VolumetricNonDirectional;
	TranslucencyDirectionalLightingIntensity = 1.0f;
	TranslucentShadowDensityScale = 0.5f;
	TranslucentSelfShadowDensityScale = 2.0f;
	TranslucentSelfShadowSecondDensityScale = 10.0f;
	TranslucentSelfShadowSecondOpacity = 0.0f;
	TranslucentBackscatteringExponent = 30.0f;
	TranslucentMultipleScatteringExtinction = FLinearColor(1.0f, 0.833f, 0.588f, 1.0f);
	TranslucentShadowStartOffset = 100.0f;

	OpacityMaskClipValue = 0.3333f;
	bCastDynamicShadowAsMasked = false;
	
	PRAGMA_DISABLE_DEPRECATION_WARNINGS
	bUsedWithStaticLighting = false;
	bUsedWithWater = false;
	bUsedWithVolumetricCloud = false;
	bUsedWithHeterogeneousVolumes = false;
	bUsedWithStaticMesh = true;
	PRAGMA_ENABLE_DEPRECATION_WARNINGS

	bEnableSeparateTranslucency_DEPRECATED = true;
	bEnableMobileSeparateTranslucency = false;
	TranslucencyPass = MTP_AfterDOF;
	bEnableResponsiveAA = false;
	bScreenSpaceReflections = false;
	bContactShadows = false;
	OITWeights = EMaterialOITWeights::Froxel;
	bTangentSpaceNormal = true;
	bUseLightmapDirectionality = true;
	bAutomaticallySetUsageInEditor = true;

	bUseMaterialAttributes = false;
	bCastRayTracedShadows = true;
	bUseTranslucencyVertexFog = true;
	bAllowFrontLayerTranslucency = true;
	bCompatibleWithLumenCardSharing = false;
	bHasPixelAnimation = false;
	bApplyCloudFogging = false;
	bIsSky = false;
	BlendableLocation = BL_SceneColorAfterTonemapping;
	BlendablePriority = 0;
	BlendableOutputAlpha = false;
	bIsBlendable = true;
	PreshaderGap = 0;
	bDisablePreExposureScale = false;
	bEnableStencilTest = false;

	// Shadow on translucent material
	bAllowTranslucentLocalLightShadow = false;
	TranslucentLocalLightShadowQuality = 0;
	TranslucentDirectionalLightShadowQuality = 0;

	// We default to false=incompatible, and rely onto the automatic detection executed from the HLSLTranslator.
	bForceCompatibleWithLightFunctionAtlas = false;

	bUseEmissiveForDynamicAreaLighting = false;
	RefractionDepthBias = 0.0f;
	MaterialDecalResponse = MDR_ColorNormalRoughness;

	SubstrateCompilationConfig = FSubstrateCompilationConfig();
	bSubstrateRoughnessTracking = true;

	bAllowDevelopmentShaderCompile = true;
	bIsMaterialEditorStatsMaterial = false;

	bRelaxRuntimeVirtualTextureRestrictions = false;
	bRelaxRuntimeVirtualTextureRestrictionsForOldContent = false;

	RefractionMethod = RM_None;
	RefractionCoverageMode = RCM_CoverageAccountedFor;
	PixelDepthOffsetMode = PDOM_AlongCameraVector;

	bAllowVariableRateShading = true;

	bIsPreviewMaterial = false;
	bIsFunctionPreviewMaterial = false;


	FloatPrecisionMode = EMaterialFloatPrecisionMode::MFPM_Default;

	bRootNodeOverridesDefaultDistortion_DEPRECATED = false;
}



void UMaterial::PreSave(FObjectPreSaveContext ObjectSaveContext)
{
	Super::PreSave(ObjectSaveContext);
#if WITH_EDITOR
	GMaterialsWithDirtyUsageFlags.RemoveAnnotation(this);
	UE::Materials::GetMaterialBuildHost().Material_PreSaveEditor(*this, ObjectSaveContext);
#endif
}

#if WITH_EDITOR
void UMaterial::OnCookEvent(UE::Cook::ECookEvent CookEvent, UE::Cook::FCookEventContext& CookContext)
{
	Super::OnCookEvent(CookEvent, CookContext);
	UE::Materials::GetMaterialCookHost().Material_OnCookEvent(*this, CookEvent, CookContext);
}
#endif

void UMaterial::PostInitProperties()
{
	LLM_SCOPE(ELLMTag::Materials);

	Super::PostInitProperties();
	
	if (HasAnyFlags(RF_ClassDefaultObject))
	{
		// CDO needs a deterministic guid for incremental cook of blueprints.
		StateId = FGuid();
	}
	else
	{
		DefaultMaterialInstance = new FDefaultMaterialInstance(this);

		// Initialize StateId to something unique, in case this is a new material
		StateId = FGuid::NewGuid();
	}
}

FMaterialResource* UMaterial::AllocateResource()
{
	LLM_SCOPE(ELLMTag::Materials);

	return new FMaterialResource();
}

void UMaterial::GetUsedTextures(TArray<UTexture*>& OutTextures, TOptional<EMaterialQualityLevel::Type> InSpecificQualityLevel, TOptional<EShaderPlatform> InSpecificShaderPlatform) const
{
	FinishPendingShaderMaps();

	OutTextures.Empty();

	if (!FPlatformProperties::IsServerOnly())
	{
		const FInt32Range QualityLevelRange = BuildQualityLevelRange(InSpecificQualityLevel);
		const FInt32Range ShaderPlatformRange = BuildShaderPlatformRange(InSpecificShaderPlatform);

		TArray<const FMaterialResource*, TInlineAllocator<4>> MatchedResources = GetMaterialResources(this, QualityLevelRange, ShaderPlatformRange);
		for (const FMaterialResource* CurrentResource : MatchedResources)
		{
			GetTextureExpressionValues(CurrentResource, OutTextures, nullptr, true, false);
		}
	}
}

void UMaterial::GetUsedTexturesAndIndices(TArray<UTexture*>& OutTextures, TArray< TArray<int32> >& OutIndices, EMaterialQualityLevel::Type QualityLevel, EShaderPlatform InShaderPlatform) const
{
	FinishPendingShaderMaps();

	OutTextures.Empty();
	OutIndices.Empty();

	check(QualityLevel != EMaterialQualityLevel::Num && InShaderPlatform != EShaderPlatform::SP_NumPlatforms);

	if (!FPlatformProperties::IsServerOnly())
	{
		const FMaterialResource* CurrentResource = FindMaterialResource(MaterialResources, InShaderPlatform, QualityLevel, true);
		if (CurrentResource)
		{
			GetTextureExpressionValues(CurrentResource, OutTextures, &OutIndices, false, false);
		}
	}
}

void UMaterial::StartCacheUniformExpressions() const
{
	bCachingUniformExpressions = true;
}

void UMaterial::FinishCacheUniformExpressions() const
{
	bCachingUniformExpressions = false;
}

#if !(UE_BUILD_SHIPPING || UE_BUILD_TEST)
void UMaterial::LogMaterialsAndTextures(FOutputDevice& Ar, int32 Indent) const
{
	const EMaterialQualityLevel::Type QualityLevel = GetCachedMaterialQualityLevel();
	const ERHIFeatureLevel::Type FeatureLevel = GMaxRHIFeatureLevel;

	Ar.Logf(TEXT("%sMaterial: %s"), FCString::Tab(Indent), *GetName());

	if (FPlatformProperties::IsServerOnly())
	{
		Ar.Logf(TEXT("%sNo Textures: IsServerOnly"), FCString::Tab(Indent + 1));
	}
	else
	{
		const FMaterialResource* MaterialResource = FindMaterialResource(MaterialResources, GetFeatureLevelShaderPlatform_Checked(FeatureLevel), QualityLevel, false);
		if (MaterialResource)
		{
			if (MaterialResource->HasValidGameThreadShaderMap())
			{
				TArray<UTexture*> Textures;
				// GetTextureExpressionValues(MaterialResource, Textures);
				{
					for (int32 TypeIndex = 0; TypeIndex < NumMaterialTextureParameterTypes; TypeIndex++)
					{
						for (const FMaterialTextureParameterInfo& Parameter : MaterialResource->GetUniformTextureExpressions((EMaterialTextureParameterType)TypeIndex))
						{
							UTexture* Texture = NULL;
							Parameter.GetGameThreadTextureValue(this, *MaterialResource, Texture);
							if (Texture)
							{
								Textures.AddUnique(Texture);
							}
						}
					}
				}

				for (UTexture* Texture : Textures)
				{
					if (Texture)
					{
						Ar.Logf(TEXT("%s%s"), FCString::Tab(Indent + 1), *Texture->GetName());
					}
				}
			}
			else
			{
				Ar.Logf(TEXT("%sNo Textures : Invalid GameThread ShaderMap"), FCString::Tab(Indent + 1));
			}
		}
		else
		{
			Ar.Logf(TEXT("%sNo Textures : Invalid MaterialResource"), FCString::Tab(Indent + 1));
		}
	}
}
#endif

void UMaterial::OverrideTexture(const UTexture* InTextureToOverride, UTexture* OverrideTexture, ERHIFeatureLevel::Type InFeatureLevel)
{
#if WITH_EDITOR
	FinishPendingShaderMaps();

	bool bShouldRecacheMaterialExpressions = false;
	ERHIFeatureLevel::Type FeatureLevelsToUpdate[1] = { InFeatureLevel };
	int32 NumFeatureLevelsToUpdate = 1;
	
	for (int32 FeatureLevelIndex = 0; FeatureLevelIndex < NumFeatureLevelsToUpdate; ++FeatureLevelIndex)
	{
		FMaterialResource* Resource = GetMaterialResource(GetFeatureLevelShaderPlatform_Checked(FeatureLevelsToUpdate[FeatureLevelIndex]));
		if (Resource)
		{
			// Iterate over both the 2D textures and cube texture expressions.
			for (int32 TypeIndex = 0; TypeIndex < NumMaterialTextureParameterTypes; TypeIndex++)
			{
				const TArrayView<const FMaterialTextureParameterInfo> Parameters = Resource->GetUniformTextureExpressions((EMaterialTextureParameterType)TypeIndex);
				// Iterate over each of the material's texture expressions.
				for (int32 ParameterIndex = 0; ParameterIndex < Parameters.Num(); ++ParameterIndex)
				{
					const FMaterialTextureParameterInfo& Parameter = Parameters[ParameterIndex];

					// Evaluate the expression the same way as the render thread, where a base material proxy has no texture parameter values and every slot uses its own default texture.
					// The named parameter default can differ from the slot default when several parameters share a name with different default textures.
					UTexture* Texture = Cast<UTexture>(Resource->GetMatDefaultTextureAtIdx(Parameter.TextureIndex));
					if (Texture != NULL && Texture == InTextureToOverride)
					{
						// Override this texture!
						Resource->TransientOverrides.SetTextureOverride((EMaterialTextureParameterType)TypeIndex, Parameter, OverrideTexture);
						bShouldRecacheMaterialExpressions = true;
					}
				}
			}
		}
	}

	if (bShouldRecacheMaterialExpressions)
	{
		RecacheUniformExpressions(false);
	}
#endif // WITH_EDITOR
}

bool ShouldRecacheMaterialExpressions(const FMaterialResource* Resource, const FHashedMaterialParameterInfo& ParameterInfo)
{
	if (!Resource)
	{
		return false;
	}

	const TArrayView<const FMaterialNumericParameterInfo> Parameters = Resource->GetUniformNumericParameterExpressions();
	// Iterate over each of the material's vector expressions.
	for (int32 i = 0; i < Parameters.Num(); ++i)
	{
		const FMaterialNumericParameterInfo& Parameter = Parameters[i];
		if (Parameter.ParameterInfo == ParameterInfo)
		{
			return true;
		}
	}

	return false;
}

void UMaterial::SetNumericParameterDefault(EMaterialParameterType Type, const FHashedMaterialParameterInfo& ParameterInfo, const UE::Shader::FValue& Value, EShaderPlatform InShaderPlatform)
{
#if WITH_EDITOR
	FMaterialResource* Resource = GetMaterialResource(InShaderPlatform);
	if (Resource)
	{
		Resource->TransientOverrides.SetNumericOverride(Type, ParameterInfo, Value);
		if (ShouldRecacheMaterialExpressions(Resource, ParameterInfo))
		{
			RecacheUniformExpressions(false);
		}
	}
#endif // #if WITH_EDITOR
}

void UMaterial::ClearNumericParameterDefault(EMaterialParameterType Type, const FHashedMaterialParameterInfo& ParameterInfo, EShaderPlatform InShaderPlatform)
{
#if WITH_EDITOR
	FMaterialResource* Resource = GetMaterialResource(InShaderPlatform);
	if (Resource)
	{
		Resource->TransientOverrides.ClearNumericOverride(Type, ParameterInfo);
		if (ShouldRecacheMaterialExpressions(Resource, ParameterInfo))
		{
			RecacheUniformExpressions(false);
		}
	}
#endif // #if WITH_EDITOR
}

void UMaterial::RecacheUniformExpressions(bool bRecreateUniformBuffer) const
{
	// Ensure that default material is available before caching expressions.
	UMaterial::GetDefaultMaterial(MD_Surface);

	if (DefaultMaterialInstance)
	{
		DefaultMaterialInstance->CacheUniformExpressions_GameThread(bRecreateUniformBuffer);
	}

#if WITH_EDITOR
	// Need to invalidate all child material instances as well.
	RecacheMaterialInstanceUniformExpressions(this, bRecreateUniformBuffer);
#endif
}

uint32 UMaterial::GetUsageFlags() const
{
	uint32 UsageFlags = 0;
	PRAGMA_DISABLE_DEPRECATION_WARNINGS
	UsageFlags |= bUsedWithSkeletalMesh ? (1u << MATUSAGE_SkeletalMesh) : 0;
	UsageFlags |= bUsedWithParticleSprites ? (1u << MATUSAGE_ParticleSprites) : 0;
	UsageFlags |= bUsedWithBeamTrails ? (1u << MATUSAGE_BeamTrails) : 0;
	UsageFlags |= bUsedWithMeshParticles ? (1u << MATUSAGE_MeshParticles) : 0;
	UsageFlags |= bUsedWithNiagaraSprites ? (1u << MATUSAGE_NiagaraSprites) : 0;
	UsageFlags |= bUsedWithNiagaraRibbons ? (1u << MATUSAGE_NiagaraRibbons) : 0;
	UsageFlags |= bUsedWithNiagaraMeshParticles ? (1u << MATUSAGE_NiagaraMeshParticles) : 0;
	UsageFlags |= bUsedWithStaticLighting ? (1u << MATUSAGE_StaticLighting) : 0;
	UsageFlags |= bUsedWithMorphTargets ? (1u << MATUSAGE_MorphTargets) : 0;
	UsageFlags |= bUsedWithSplineMeshes ? (1u << MATUSAGE_SplineMesh) : 0;
	UsageFlags |= bUsedWithInstancedStaticMeshes ? (1u << MATUSAGE_InstancedStaticMeshes) : 0;
	UsageFlags |= bUsedWithGeometryCollections ? (1u << MATUSAGE_GeometryCollections) : 0;
	UsageFlags |= bUsedWithClothing ? (1u << MATUSAGE_Clothing) : 0;
	UsageFlags |= bUsedWithGeometryCache ? (1u << MATUSAGE_GeometryCache) : 0;
	UsageFlags |= bUsedWithWater ? (1u << MATUSAGE_Water) : 0;
	UsageFlags |= bUsedWithHairStrands ? (1u << MATUSAGE_HairStrands) : 0;
	UsageFlags |= bUsedWithLidarPointCloud ? (1u << MATUSAGE_LidarPointCloud) : 0;
	UsageFlags |= bUsedWithVirtualHeightfieldMesh ? (1u << MATUSAGE_VirtualHeightfieldMesh) : 0;
	UsageFlags |= bUsedWithNanite ? (1u << MATUSAGE_Nanite) : 0;
	UsageFlags |= bUsedWithVoxels ? (1u << MATUSAGE_Voxels) : 0;
	UsageFlags |= bUsedWithCurves ? (1u << MATUSAGE_Curves) : 0;
	UsageFlags |= bUsedWithNaniteAssemblies ? (1u << MATUSAGE_NaniteAssemblies) : 0;
	UsageFlags |= bUsedWithGridSampleGrass ? (1u << MATUSAGE_GridSampleGrass) : 0;
	UsageFlags |= bUsedWithVolumetricCloud ? (1u << MATUSAGE_VolumetricCloud) : 0;
	UsageFlags |= bUsedWithHeterogeneousVolumes ? (1u << MATUSAGE_HeterogeneousVolumes) : 0;
	UsageFlags |= bUsedWithStaticMesh ? (1u << MATUSAGE_StaticMesh) : 0;
	UsageFlags |= bUsedWithEditorCompositing ? (1u << MATUSAGE_EditorCompositing) : 0;
	UsageFlags |= bUsedWithNeuralNetworks ? (1u << MATUSAGE_NeuralNetworks) : 0;
	UsageFlags |= bUsedWithMeshDeformer ? (1u << MATUSAGE_MeshDeformer) : 0;
	UsageFlags |= bUsedWithInstancedSkinnedMesh ? (1u << MATUSAGE_InstancedSkinnedMesh) : 0;
	PRAGMA_ENABLE_DEPRECATION_WARNINGS
	return UsageFlags;
}

bool UMaterial::GetUsageByFlag(EMaterialUsage Usage) const
{
	bool UsageValue = false;
	PRAGMA_DISABLE_DEPRECATION_WARNINGS
	switch(Usage)
	{
		case MATUSAGE_SkeletalMesh: UsageValue = bUsedWithSkeletalMesh; break;
		case MATUSAGE_ParticleSprites: UsageValue = bUsedWithParticleSprites; break;
		case MATUSAGE_BeamTrails: UsageValue = bUsedWithBeamTrails; break;
		case MATUSAGE_MeshParticles: UsageValue = bUsedWithMeshParticles; break;
		case MATUSAGE_NiagaraSprites: UsageValue = bUsedWithNiagaraSprites; break;
		case MATUSAGE_NiagaraRibbons: UsageValue = bUsedWithNiagaraRibbons; break;
		case MATUSAGE_NiagaraMeshParticles: UsageValue = bUsedWithNiagaraMeshParticles; break;
		case MATUSAGE_StaticLighting: UsageValue = bUsedWithStaticLighting; break;
		case MATUSAGE_MorphTargets: UsageValue = bUsedWithMorphTargets; break;
		case MATUSAGE_SplineMesh: UsageValue = bUsedWithSplineMeshes; break;
		case MATUSAGE_InstancedStaticMeshes: UsageValue = bUsedWithInstancedStaticMeshes; break;
		case MATUSAGE_GeometryCollections: UsageValue = bUsedWithGeometryCollections; break;
		case MATUSAGE_Clothing: UsageValue = bUsedWithClothing; break;
		case MATUSAGE_GeometryCache: UsageValue = bUsedWithGeometryCache; break;
		case MATUSAGE_Water: UsageValue = bUsedWithWater; break;
		case MATUSAGE_HairStrands: UsageValue = bUsedWithHairStrands; break;
		case MATUSAGE_LidarPointCloud: UsageValue = bUsedWithLidarPointCloud; break;
		case MATUSAGE_VirtualHeightfieldMesh: UsageValue = bUsedWithVirtualHeightfieldMesh; break;
		case MATUSAGE_Nanite: UsageValue = bUsedWithNanite; break;
		case MATUSAGE_Voxels: UsageValue = bUsedWithVoxels; break;
		case MATUSAGE_Curves: UsageValue = bUsedWithCurves; break;
		case MATUSAGE_NaniteAssemblies: UsageValue = bUsedWithNaniteAssemblies; break;
		case MATUSAGE_GridSampleGrass: UsageValue = bUsedWithGridSampleGrass; break;
		case MATUSAGE_VolumetricCloud: UsageValue = bUsedWithVolumetricCloud; break;
		case MATUSAGE_HeterogeneousVolumes: UsageValue = bUsedWithHeterogeneousVolumes; break;
		case MATUSAGE_StaticMesh: UsageValue = bUsedWithStaticMesh; break;
		case MATUSAGE_EditorCompositing: UsageValue = bUsedWithEditorCompositing; break;
		case MATUSAGE_NeuralNetworks: UsageValue = bUsedWithNeuralNetworks; break;
		case MATUSAGE_MeshDeformer: UsageValue = bUsedWithMeshDeformer; break;
		case MATUSAGE_InstancedSkinnedMesh: UsageValue = bUsedWithInstancedSkinnedMesh; break;
		default: UE_LOGF(LogMaterial, Fatal,"Unknown material usage: %u", (int32)Usage);
	};
	PRAGMA_ENABLE_DEPRECATION_WARNINGS
	return UsageValue;
}

bool UMaterial::IsUsageFlagDirty(EMaterialUsage Usage)
{
#if WITH_EDITOR
	return GMaterialsWithDirtyUsageFlags.GetAnnotation(this).IsUsageFlagDirty(Usage);
#else
	return false;
#endif
}

// Deprecated in 5.7
bool UMaterial::IsCompilingOrHadCompileError(ERHIFeatureLevel::Type InFeatureLevel)
{
	return IsCompilingOrHadCompileError(GetFeatureLevelShaderPlatform_Checked(InFeatureLevel));
}

bool UMaterial::IsCompilingOrHadCompileError(EShaderPlatform InShaderPlatform)
{
	const FMaterialResource* Res = GetMaterialResource(InShaderPlatform);
	return Res == nullptr || Res->GetGameThreadShaderMap() == nullptr;
}



void UMaterial::MarkUsageFlagDirty(EMaterialUsage Usage, bool CurrentValue, bool NewValue)
{
#if WITH_EDITOR
	if (CurrentValue != NewValue)
	{
		FMaterialsWithDirtyUsageFlags Annotation = GMaterialsWithDirtyUsageFlags.GetAnnotation(this);
		Annotation.MarkUsageFlagDirty(Usage);
		GMaterialsWithDirtyUsageFlags.AddAnnotation(this, MoveTemp(Annotation));
	}
#endif
}
void UMaterial::SetUsageByFlag(EMaterialUsage Usage, bool NewValue)
{
	bool bOldValue = GetUsageByFlag(Usage);
	MarkUsageFlagDirty(Usage, bOldValue, NewValue);

	PRAGMA_DISABLE_DEPRECATION_WARNINGS
	switch(Usage)
	{
		case MATUSAGE_SkeletalMesh:
		{
			bUsedWithSkeletalMesh = NewValue; break;
		}
		case MATUSAGE_ParticleSprites:
		{
			bUsedWithParticleSprites = NewValue; break;
		}
		case MATUSAGE_BeamTrails:
		{
			bUsedWithBeamTrails = NewValue; break;
		}
		case MATUSAGE_MeshParticles:
		{
			bUsedWithMeshParticles = NewValue; break;
		}
		case MATUSAGE_NiagaraSprites:
		{
			bUsedWithNiagaraSprites = NewValue; break;
		}
		case MATUSAGE_NiagaraRibbons:
		{
			bUsedWithNiagaraRibbons = NewValue; break;
		}
		case MATUSAGE_NiagaraMeshParticles:
		{
			bUsedWithNiagaraMeshParticles = NewValue; break;
		}
		case MATUSAGE_StaticLighting:
		{
			bUsedWithStaticLighting = NewValue; break;
		}
		case MATUSAGE_MorphTargets:
		{
			bUsedWithMorphTargets = NewValue; break;
		}
		case MATUSAGE_SplineMesh:
		{
			bUsedWithSplineMeshes = NewValue; break;
		}
		case MATUSAGE_InstancedStaticMeshes:
		{
			bUsedWithInstancedStaticMeshes = NewValue; break;
		}
		case MATUSAGE_GeometryCollections:
		{
			bUsedWithGeometryCollections = NewValue; break;
		}
		case MATUSAGE_Clothing:
		{
			bUsedWithClothing = NewValue; break;
		}
		case MATUSAGE_GeometryCache:
		{
			bUsedWithGeometryCache = NewValue; break;
		}
		case MATUSAGE_Water:
		{
			bUsedWithWater = NewValue; break;
		}
		case MATUSAGE_HairStrands:
		{
			bUsedWithHairStrands = NewValue; break;
		}
		case MATUSAGE_LidarPointCloud:
		{
			bUsedWithLidarPointCloud = NewValue; break;
		}
		case MATUSAGE_VirtualHeightfieldMesh:
		{
			bUsedWithVirtualHeightfieldMesh = NewValue; break;
		}
		case MATUSAGE_Nanite:
		{
			bUsedWithNanite = NewValue; break;
		}
		case MATUSAGE_Voxels:
		{
			bUsedWithVoxels = NewValue; break;
		}
		case MATUSAGE_Curves:
		{
			bUsedWithCurves = NewValue; break;
		}
		case MATUSAGE_NaniteAssemblies:
		{
			bUsedWithNaniteAssemblies = NewValue; break;
		}
		case MATUSAGE_GridSampleGrass:
		{
			bUsedWithGridSampleGrass = NewValue; break;
		}
		case MATUSAGE_VolumetricCloud:
		{
			bUsedWithVolumetricCloud = NewValue; break;
		}
		case MATUSAGE_HeterogeneousVolumes:
		{
			bUsedWithHeterogeneousVolumes = NewValue; break;
		}
		case MATUSAGE_StaticMesh:
		{
			bUsedWithStaticMesh = NewValue; break;
		}
		case MATUSAGE_EditorCompositing:
		{
			bUsedWithEditorCompositing = NewValue; break;
		}
		case MATUSAGE_NeuralNetworks:
		{
			bUsedWithNeuralNetworks = NewValue; break;
		}
		case MATUSAGE_MeshDeformer:
		{
			bUsedWithMeshDeformer = NewValue; break;
		}
		case MATUSAGE_InstancedSkinnedMesh:
		{
			bUsedWithInstancedSkinnedMesh = NewValue; break;
		}
		default: UE_LOGF(LogMaterial, Fatal, "Unknown material usage: %u", (int32)Usage);
	};
	PRAGMA_ENABLE_DEPRECATION_WARNINGS
}


bool UMaterial::SetMaterialUsage(EMaterialUsage Usage)
{
	// Material usage is only relevant for materials that can be applied onto a mesh / use with different vertex factories.
	if (MaterialDomain != MD_Surface && MaterialDomain != MD_DeferredDecal && MaterialDomain != MD_Volume)
	{
		return false;
	}

	// Check that the material has been flagged for use with the given usage flag.
	if (!GetUsageByFlag(Usage) && !bUsedAsSpecialEngineMaterial)
	{
#if WITH_EDITOR
		return GetPartial<FMaterialInterfaceExtension>().SetMaterialUsageEditor(static_cast<int32>(Usage));
#else
		const uint32 UsageFlagBit = (1u << Usage);
		if ((UsageFlagWarnings & UsageFlagBit) == 0)
		{
			UE_LOGF(LogMaterial, Warning, "Material %ls missing usage flag %ls! Default Material will be used in game.", *GetPathName(), *GetUsageName(Usage));

			if (bAutomaticallySetUsageInEditor)
			{
				UE_LOGF(LogMaterial, Warning, "     The material will recompile every editor launch until resaved.");
			}

			UsageFlagWarnings |= UsageFlagBit;
		}

		// Return failure if the flag is missing in game, since compiling shaders in game is not supported on some platforms.
		return false;
#endif
	}
	return true;
}

#if WITH_EDITOR
void UMaterial::FixupMaterialUsageAfterLoad()
{
	// All we need to do here is mark the package dirty as the usage itself was set on load.
	MarkPackageDirty();
}
#endif // WITH_EDITOR

#if WITH_EDITORONLY_DATA
bool UMaterial::IterateDependentFunctions(TFunctionRef<bool(UMaterialFunctionInterface*)> Predicate) const
{
	return GetPartial<FMaterialInterfaceExtension>().IterateDependentFunctions(Predicate);
}

void UMaterial::GetDependentFunctions(TArray<UMaterialFunctionInterface*>& DependentFunctions) const
{
	IterateDependentFunctions([&DependentFunctions](UMaterialFunctionInterface* MaterialFunction) -> bool
	{
		DependentFunctions.AddUnique(MaterialFunction);
		return true;
	});
}
#endif // WITH_EDITORONLY_DATA

UMaterial* UMaterial::GetMaterial()
{
	return this;
}

const UMaterial* UMaterial::GetMaterial() const
{
	return this;
}

const UMaterial* UMaterial::GetMaterial_Concurrent(TMicRecursionGuard) const
{
	return this;
}

void UMaterial::GetMaterialInheritanceChain(FMaterialInheritanceChain& OutChain) const
{
	check(!OutChain.BaseMaterial);
	OutChain.BaseMaterial = this;
	if (!OutChain.CachedExpressionData)
	{
		const FMaterialCachedExpressionData* LocalData = CachedExpressionData.Get();
		OutChain.CachedExpressionData = LocalData ? LocalData : &FMaterialCachedExpressionData::EmptyData;
		OutChain.CachedExpressionDataOwner = this;
	}
}



#if WITH_EDITOR
void UMaterial::UpdateCachedExpressionData()
{
	GetPartial<FMaterialInterfaceEditorEvents>().UpdateCachedExpressionData();
}
#endif // WITH_EDITOR

bool UMaterial::GetParameterValue(EMaterialParameterType Type, const FMemoryImageMaterialParameterInfo& ParameterInfo, FMaterialParameterMetadata& OutResult, EMaterialGetParameterValueFlags Flags) const
{
	if (EnumHasAnyFlags(Flags, EMaterialGetParameterValueFlags::CheckNonOverrides) && CachedExpressionData)
	{
		return CachedExpressionData->GetParameterValue(Type, ParameterInfo, OutResult, *this);
	}

	return false;
}

bool UMaterial::GetMaterialLayers(FMaterialLayersFunctions& OutLayers, TMicRecursionGuard) const
{
	if (CachedExpressionData && CachedExpressionData->bHasMaterialLayers)
	{
		OutLayers.GetRuntime() = CachedExpressionData->MaterialLayers;
#if WITH_EDITORONLY_DATA
		if (CachedExpressionData->EditorOnlyData)
		{
			// cooked materials can strip out material layer information
			if (CachedExpressionData->EditorOnlyData->MaterialLayers.LayerStates.Num() != 0)
			{
				OutLayers.EditorOnly = CachedExpressionData->EditorOnlyData->MaterialLayers;
#if WITH_EDITOR
				OutLayers.Validate();
#endif
			}
			else
			{
				return false;
			}
		}
#endif // WITH_EDITORONLY_DATA
		return true;
	}
	return false;
}

bool UMaterial::GetRefractionSettings(float& OutBiasValue) const
{
	OutBiasValue = RefractionDepthBias;
	return true;
}

EBlendableLocation UMaterial::GetBlendableLocation(const UMaterial* Base) const
{
	check(Base == this);
	return BlendableLocation;
}

int32 UMaterial::GetBlendablePriority(const UMaterial* Base) const
{
	check(Base == this);
	return BlendablePriority;
}

void UMaterial::GetDependencies(TSet<UMaterialInterface*>& Dependencies) 
{
	Dependencies.Add(this);
}

FMaterialRenderProxy* UMaterial::GetRenderProxy() const
{
	return DefaultMaterialInstance;
}


UMaterialInterface* UMaterial::GetNaniteOverride(TMicRecursionGuard RecursionGuard) const
{
	return NaniteOverrideMaterial.GetOverrideMaterial();
}

USubsurfaceProfile* UMaterial::GetSubsurfaceProfile_Internal() const
{
	checkSlow(IsInGameThread());
	return SubsurfaceProfile;
}

uint32 UMaterial::NumSubsurfaceProfileRoot_Internal() const
{
	return SubsurfaceProfiles.Num();
}

USubsurfaceProfile* UMaterial::GetSubsurfaceProfileRoot_Internal(uint32 Index) const
{
	checkSlow(IsInGameThread());
	check(Index < uint32(SubsurfaceProfiles.Num()));
	return SubsurfaceProfiles[Index];
}

USubsurfaceProfile* UMaterial::GetSubsurfaceProfileOverride_Internal() const
{
	checkSlow(IsInGameThread());
	return nullptr; // No override for root material
}

uint32 UMaterial::NumSpecularProfile_Internal() const
{
	return SpecularProfiles.Num();
}

USpecularProfile* UMaterial::GetSpecularProfile_Internal(uint32 Index) const
{
	checkSlow(IsInGameThread());
	check(Index < uint32(SpecularProfiles.Num()));
	return SpecularProfiles[Index];
}

/** Helper functions for text output of properties... */
#ifndef CASE_ENUM_TO_TEXT
#define CASE_ENUM_TO_TEXT(txt) case txt: return TEXT(#txt);
#endif

#ifndef TEXT_TO_ENUM
#define TEXT_TO_ENUM(eVal, txt)		if (FCString::Stricmp(TEXT(#eVal), txt) == 0)	return eVal;
#endif

const TCHAR* UMaterial::GetMaterialShadingModelString(EMaterialShadingModel InMaterialShadingModel)
{
	switch (InMaterialShadingModel)
	{
		FOREACH_ENUM_EMATERIALSHADINGMODEL(CASE_ENUM_TO_TEXT)
	}
	return TEXT("MSM_DefaultLit");
}

EMaterialShadingModel UMaterial::GetMaterialShadingModelFromString(const TCHAR* InMaterialShadingModelStr)
{
	#define TEXT_TO_SHADINGMODEL(m) TEXT_TO_ENUM(m, InMaterialShadingModelStr);
	FOREACH_ENUM_EMATERIALSHADINGMODEL(TEXT_TO_SHADINGMODEL)
	#undef TEXT_TO_SHADINGMODEL
	return MSM_DefaultLit;
}

const TCHAR* UMaterial::GetBlendModeString(EBlendMode InBlendMode)
{
	const bool bSubstrateEnabled = Substrate::IsSubstrateEnabled();
	switch (InBlendMode)
	{
	case BLEND_Opaque:							return TEXT("BLEND_Opaque");
	case BLEND_Masked:							return TEXT("BLEND_Masked");
	// BLEND_Translucent & BLEND_TranslucentGreyTransmittance are mapped onto the same enum index
	case BLEND_Translucent:						return bSubstrateEnabled ? TEXT("BLEND_TranslucentGreyTransmittance") : TEXT("BLEND_Translucent");
	case BLEND_Additive:						return TEXT("BLEND_Additive");
	// BLEND_Modulate & BLEND_ColoredTransmittanceOnly are mapped onto the same enum index
	case BLEND_Modulate:						return bSubstrateEnabled ? TEXT("BLEND_ColoredTransmittanceOnly") : TEXT("BLEND_Modulate");
	case BLEND_AlphaComposite:					return TEXT("BLEND_AlphaComposite");
	case BLEND_AlphaHoldout:					return TEXT("BLEND_AlphaHoldout");
	case BLEND_TranslucentColoredTransmittance: return bSubstrateEnabled ? TEXT("BLEND_TranslucentColoredTransmittance") : TEXT("BLEND_TranslucentColoredTransmittance_SUBSTRATEONLY");
	}
	return TEXT("BLEND_Opaque");
}

EBlendMode UMaterial::GetBlendModeFromString(const TCHAR* InBlendModeStr)
{
	#define TEXT_TO_BLENDMODE(b) TEXT_TO_ENUM(b, InBlendModeStr);
	FOREACH_ENUM_EBLENDMODE(TEXT_TO_BLENDMODE)
	#undef TEXT_TO_BLENDMODE
	return BLEND_Opaque;
}

static FAutoConsoleVariable GCompileMaterialsForShaderFormatCVar(
	TEXT("r.CompileMaterialsForShaderFormat"),
	TEXT(""),
	TEXT("When enabled, compile materials for this shader format in addition to those for the running platform.\n")
	TEXT("Note that these shaders are compiled and immediately tossed. This is only useful when directly inspecting output via r.DebugDumpShaderInfo.")
	);



#if WITH_EDITOR
uint64 UMaterial::GetForceRecompileTextureIdsHash() const
{
	return GetPartial<FMaterialInterfaceEditorEvents>().GetForceRecompileTextureIdsHash();
}
#endif // WITH_EDITOR

UE_TRACE_EVENT_BEGIN(Cpu, CacheResourceShadersForRendering, NoSync)
	UE_TRACE_EVENT_FIELD(UE::Trace::WideString, MaterialName)
UE_TRACE_EVENT_END()

void UMaterial::CacheResourceShadersForRendering(bool bRegenerateId, EMaterialShaderPrecompileMode PrecompileMode)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(UMaterial::CacheResourceShadersForRendering);

#if CPUPROFILERTRACE_ENABLED
	FString TraceMaterialName;
	if (UE_TRACE_CHANNELEXPR_IS_ENABLED(CpuChannel))
	{
		TraceMaterialName = GetFullName();
	}
	UE_TRACE_LOG_SCOPED_T(Cpu, CacheResourceShadersForRendering, CpuChannel)
		<< CacheResourceShadersForRendering.MaterialName(*TraceMaterialName);
#endif

	BeginCacheResourceShadersForRendering(bRegenerateId, PrecompileMode);
	FinishCacheResourceShadersForRendering();
}

void UMaterial::BeginCacheResourceShadersForRendering(bool bRegenerateId, EMaterialShaderPrecompileMode PrecompileMode)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(UMaterial::BeginCacheResourceShadersForRendering);

#if WITH_EDITOR
	UE::Materials::IMaterialBuildHost& BuildHost = UE::Materials::GetMaterialBuildHost();
	const bool bAddedResourceCacheOwner = BuildHost.AsyncCache_EnterResourceCacheScope(*this);
	ON_SCOPE_EXIT { BuildHost.AsyncCache_LeaveResourceCacheScope(*this, bAddedResourceCacheOwner); };
	if (BuildHost.AsyncCache_PrepareForResourceCache(*this, true))
	{
		// A graph edit need not have reached a shader-invalidating PostEdit. Renew before acquiring any resource or key.
		FlushRenderingCommands();
		UpdateCachedExpressionData();
		bRegenerateId = true;
	}

	// Always rebuild the shading model field on recompile
	GetPartial<FMaterialInterfaceExtension>().RebuildShadingModelField();
#endif //WITH_EDITOR

	if (bRegenerateId)
	{
		// Regenerate this material's Id if requested
		// Since we can't provide an explanation for why we've been asked to change the guid.
		// We can't give this function a unique transformation id, let it generate a new one.
		ReleaseResourcesAndMutateDDCKey();
	}

#if WITH_EDITOR
	BuildHost.AsyncCache_NotifyResourcesCached(*this);
#endif

	if (FApp::CanEverRender())
	{
#if WITH_EDITOR
		// Record the texture state the shadermap ids are about to be built from.
		CachedForceRecompileTextureIdsHash = GetForceRecompileTextureIdsHash();
#endif

		const EMaterialQualityLevel::Type ActiveQualityLevel = GetCachedMaterialQualityLevel();
		uint32 FeatureLevelsToCompile = GetFeatureLevelsToCompileForRendering();

		TArray<FMaterialResource*> ResourcesToCache;
		while (FeatureLevelsToCompile != 0)
		{
			const ERHIFeatureLevel::Type FeatureLevel = (ERHIFeatureLevel::Type)FBitSet::GetAndClearNextBit(FeatureLevelsToCompile);
			const EShaderPlatform ShaderPlatform = GShaderPlatformForFeatureLevel[FeatureLevel];

#if WITH_RUNTIME_FEATURE_LEVEL_SWITCH
			// Only cache for the matching feature level.
			if (AllowRuntimeFeatureLevelSwitch() && FeatureLevel != GetRuntimeSwitchedFeatureLevel())
			{
				continue;
			}
#endif

			// Only cache shaders for the quality level that will actually be used to render
			// In cooked build, there is no shader compilation but this is still needed
			// to register the loaded shadermap
			FMaterialResource* CurrentResource = FindOrCreateMaterialResource(MaterialResources, this, nullptr, ShaderPlatform, ActiveQualityLevel);
			check(CurrentResource);

			ResourcesToCache.Reset();
			ResourcesToCache.Add(CurrentResource);
#if WITH_EDITOR
			BeginCacheShadersForResources(ShaderPlatform, ResourcesToCache, PrecompileMode);
#else
			CacheShadersForResources(ShaderPlatform, ResourcesToCache, PrecompileMode);
#endif
		}
	}
}

void UMaterial::FinishCacheResourceShadersForRendering()
{
	TRACE_CPUPROFILER_EVENT_SCOPE(UMaterial::FinishCacheResourceShadersForRendering);

	if (FApp::CanEverRender())
	{
#if WITH_EDITOR
		UE::Materials::IMaterialBuildHost& BuildHost = UE::Materials::GetMaterialBuildHost();
		for (FMaterialResource* MaterialResource : MaterialResources)
		{
			// Pending resources are finished by the tracker once their asynchronous work is done, instead of blocking on it here.
			if (!BuildHost.AsyncCache_IsPending(*MaterialResource))
			{
				MaterialResource->FinishCacheShaders();
			}
		}

		FString AdditionalFormatToCache = GCompileMaterialsForShaderFormatCVar->GetString();
		if (!AdditionalFormatToCache.IsEmpty())
		{
			EShaderPlatform AdditionalPlatform = ShaderFormatToLegacyShaderPlatform(FName(*AdditionalFormatToCache));
			if (AdditionalPlatform != SP_NumPlatforms)
			{
				TArray<FMaterialResourceForCooking> CookResourcesToCache;
				CacheResourceShadersForCooking(AdditionalPlatform, CookResourcesToCache);
			}
		}

		// Recaching walks every material instance. The tracker recaches once the pending resources are finished.
		if (BuildHost.AsyncCache_HasPendingDependency(*this))
		{
			return;
		}
#endif

		TRACE_CPUPROFILER_EVENT_SCOPE(UMaterial::RecacheUniformExpressions);
		RecacheUniformExpressions(true);
	}
}

#if WITH_EDITOR
void UMaterial::CacheResourceShadersForCooking(EShaderPlatform ShaderPlatform,
	TArray<FMaterialResourceForCooking>& OutCachedMaterialResources, const ITargetPlatform* TargetPlatform,
	bool bBlocking)
{
	UE::Materials::GetMaterialCookHost().Material_CacheResourceShadersForCooking(*this, ShaderPlatform, OutCachedMaterialResources, TargetPlatform, bBlocking);
}
#endif // WITH_EDITOR

void UMaterial::GetNewResources(EShaderPlatform ShaderPlatform, TArray<FMaterialResource*>& NewResourcesToCache)
{
	ERHIFeatureLevel::Type TargetFeatureLevel = GetMaxSupportedFeatureLevel(ShaderPlatform);

	TArray<bool, TInlineAllocator<EMaterialQualityLevel::Num> > QualityLevelsUsed;
	GetQualityLevelUsageForCooking(QualityLevelsUsed, ShaderPlatform);

	UMaterialShaderQualitySettings* MaterialShaderQualitySettings = UMaterialShaderQualitySettings::Get();
	const UShaderPlatformQualitySettings* MaterialQualitySettings = MaterialShaderQualitySettings ? MaterialShaderQualitySettings->GetShaderPlatformQualitySettings(ShaderPlatform) : nullptr;
	bool bNeedDefaultQuality = false;

	for (int32 QualityLevelIndex = 0; QualityLevelIndex < EMaterialQualityLevel::Num; QualityLevelIndex++)
	{
		// Add all quality levels actually used
		if (QualityLevelsUsed[QualityLevelIndex])
		{
			FMaterialResource* NewResource = AllocateResource();
			NewResource->SetMaterial(this, nullptr, ShaderPlatform, (EMaterialQualityLevel::Type)QualityLevelIndex);
			NewResourcesToCache.Add(NewResource);
		}
		else if (!MaterialQualitySettings || !MaterialQualitySettings->GetQualityOverrides((EMaterialQualityLevel::Type)QualityLevelIndex).bDiscardQualityDuringCook)
		{
			// don't have an explicit resource for this quality level, but still need to support it, so make sure we include a default quality resource
			bNeedDefaultQuality = true;
		}
	}

	if (bNeedDefaultQuality)
	{
		FMaterialResource* NewResource = AllocateResource();
		NewResource->SetMaterial(this, nullptr, ShaderPlatform);
		NewResourcesToCache.Add(NewResource);
	}
}

namespace MaterialImpl
{
	void HandleCacheShadersForResourcesErrors(bool bSuccess, EShaderPlatform ShaderPlatform, UMaterial* This, FMaterialResource* CurrentResource)
	{
		if (!bSuccess)
		{
			const bool bIsDefaultMaterial = This->IsDefaultMaterial();
			bool bFatalIfIncomplete = bIsDefaultMaterial;
#if WITH_RUNTIME_FEATURE_LEVEL_SWITCH
			// Default materials that don't have a shader map for the secondary shader platform but are unused shouldn't cause a fatal error.
			if (bIsDefaultMaterial && AllowRuntimeFeatureLevelSwitch() && ShaderPlatform != GMaxRHIShaderPlatform)
			{
				bFatalIfIncomplete = false;
			}
#endif
			FString ErrorString;
			if (bIsDefaultMaterial)
			{
				ErrorString += FString::Printf(TEXT("Failed to compile Default Material for platform %s!\n"),
					*LegacyShaderPlatformToShaderFormat(ShaderPlatform).ToString());
			}
			else
			{
				ErrorString += FString::Printf(TEXT("Failed to compile Material for platform %s, Default Material will be used in game.\n"),
					*LegacyShaderPlatformToShaderFormat(ShaderPlatform).ToString());
			}

#if WITH_EDITOR
			const TArray<FString>& CompileErrors = CurrentResource->GetCompileErrors();
			for (int32 ErrorIndex = 0; ErrorIndex < CompileErrors.Num(); ErrorIndex++)
			{
				ErrorString += FString::Printf(TEXT("	%s\n"), *CompileErrors[ErrorIndex]);
			}
#endif
			
			if (bIsDefaultMaterial)
			{
				if (UE::Materials::GetMaterialBuildHost().AreShaderErrorsFatal() && bFatalIfIncomplete)
				{
					UE_ASSET_LOG(LogMaterial, Fatal, This, TEXT("%s"), *ErrorString);
				}
				else
				{
					UE_ASSET_LOG(LogMaterial, Error, This, TEXT("%s"), *ErrorString);
				}
			}
			else if (ShouldMaterialLogErrorOnFailure())
			{
				UE_ASSET_LOG(LogMaterial, Error, This, TEXT("%s"), *ErrorString);
			}
			else
			{
				UE_ASSET_LOG(LogMaterial, Warning, This, TEXT("%s"), *ErrorString);
			}
		}
	}
}

void UMaterial::CacheShadersForResources(EShaderPlatform ShaderPlatform, const TArray<FMaterialResource*>& ResourcesToCache, EMaterialShaderPrecompileMode PrecompileMode, const ITargetPlatform* TargetPlatform)
{
#if WITH_EDITOR
	check(!HasAnyFlags(RF_NeedPostLoad));
#endif
	for (int32 ResourceIndex = 0; ResourceIndex < ResourcesToCache.Num(); ResourceIndex++)
	{
		FMaterialResource* CurrentResource = ResourcesToCache[ResourceIndex];
		const bool bSuccess = CurrentResource->CacheShaders(PrecompileMode, TargetPlatform);

		MaterialImpl::HandleCacheShadersForResourcesErrors(bSuccess, ShaderPlatform, this, CurrentResource);
	}
}

#if WITH_EDITOR

void UMaterial::BeginCacheShadersForResources(EShaderPlatform ShaderPlatform, const TArray<FMaterialResource*>& ResourcesToCache, EMaterialShaderPrecompileMode PrecompileMode, const ITargetPlatform* TargetPlatform)
{
	check(!HasAnyFlags(RF_NeedPostLoad));

	for (int32 ResourceIndex = 0; ResourceIndex < ResourcesToCache.Num(); ResourceIndex++)
	{
		FMaterialResource* CurrentResource = ResourcesToCache[ResourceIndex];
		CurrentResource->BeginCacheShaders(PrecompileMode, TargetPlatform,
			[WeakThis = MakeWeakObjectPtr(this), CurrentResource, ShaderPlatform](bool bSuccess)
			{
				if (UMaterial* This = WeakThis.Get())
				{
					MaterialImpl::HandleCacheShadersForResourcesErrors(bSuccess, ShaderPlatform, This, CurrentResource);
				}
			}
		);
	}
}

#endif

void UMaterial::CacheShaders(EMaterialShaderPrecompileMode CompileMode)
{
	CacheResourceShadersForRendering(false, CompileMode);
}

#if WITH_RUNTIME_FEATURE_LEVEL_SWITCH
int64 UMaterial::ReleaseRuntimeFeatureLevelSwitchShaderCode(EShaderPlatform InactivePlatform)
{
	if (!AllowRuntimeFeatureLevelSwitch())
	{
		return 0;
	}
	const EShaderPlatform SecondarySP = GShaderPlatformForFeatureLevel[ERHIFeatureLevel::ES3_1];
	if (!IsRuntimeFeatureLevelSwitchSecondaryPlatform(SecondarySP) || SecondarySP == GMaxRHIShaderPlatform)
	{
		return 0;
	}
	if (InactivePlatform != SecondarySP && InactivePlatform != GMaxRHIShaderPlatform)
	{
		return 0;
	}
	int64 ReleasedBytes = 0;
	for (FMaterialResource* Resource : MaterialResources)
	{
		if (Resource && Resource->GetShaderPlatform() == InactivePlatform)
		{
			if (FMaterialShaderMap* ShaderMap = Resource->GetGameThreadShaderMap())
			{
				// Resources can share a map but the shader code can't be freed twice, so it's fine.
				if (FShaderMapResource* MapResource = ShaderMap->GetResource())
				{
					ReleasedBytes += MapResource->ReleaseInactivePlatformShaderResources();
				}
			}
		}
	}
	return ReleasedBytes;
}

void UMaterial::PreloadRuntimeFeatureLevelSwitchShaderCode(EShaderPlatform TargetPlatform, FGraphEventArray& OutCompletionEvents)
{
	// Unlike ReleaseRuntimeFeatureLevelSwitchShaderCode, be careful to avoid redundant preload.
	TSet<FShaderMapResource*, DefaultKeyFuncs<FShaderMapResource*>, TInlineSetAllocator<8>> PreloadedResources;
	for (FMaterialResource* Resource : MaterialResources)
	{
		if (Resource && Resource->GetShaderPlatform() == TargetPlatform)
		{
			if (FMaterialShaderMap* ShaderMap = Resource->GetGameThreadShaderMap())
			{
				if (FShaderMapResource* MapResource = ShaderMap->GetResource())
				{
					bool bAlreadyPreloaded = false;
					PreloadedResources.Add(MapResource, &bAlreadyPreloaded);
					if (!bAlreadyPreloaded)
					{
						MapResource->PreloadShaderMap(OutCompletionEvents);
					}
				}
			}
		}
	}
}
#endif

#if WITH_EDITOR
void UMaterial::CacheGivenTypesForCooking(EShaderPlatform ShaderPlatform, ERHIFeatureLevel::Type FeatureLevel, EMaterialQualityLevel::Type QualityLevel, const TArray<const FVertexFactoryType*>& VFTypes, const TArray<const FShaderPipelineType*> PipelineTypes, const TArray<const FShaderType*>& ShaderTypes)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(UMaterial::CacheGivenTypes);
	UE::Materials::IMaterialBuildHost& BuildHost = UE::Materials::GetMaterialBuildHost();
	const bool bAddedResourceCacheOwner = BuildHost.AsyncCache_EnterResourceCacheScope(*this);
	ON_SCOPE_EXIT { BuildHost.AsyncCache_LeaveResourceCacheScope(*this, bAddedResourceCacheOwner); };
	BuildHost.AsyncCache_PrepareForResourceCache(*this, false);

	if (QualityLevel == EMaterialQualityLevel::Num)
	{
		QualityLevel = GetCachedMaterialQualityLevel();
	}

	FMaterialResource* CurrentResource = FindOrCreateMaterialResource(MaterialResources, this, nullptr, ShaderPlatform, QualityLevel);
	check(CurrentResource);

	// Prepare the resource for compilation, but don't compile the completed shader map.
	const bool bSuccess = CurrentResource->CacheShaders(EMaterialShaderPrecompileMode::None);
	if (bSuccess)
	{
		CurrentResource->CacheGivenTypes(VFTypes, PipelineTypes, ShaderTypes);
	}
}
#endif

bool UMaterial::IsComplete() const
{
	bool bComplete = true;
	if (FApp::CanEverRender())
	{
		const EMaterialQualityLevel::Type ActiveQualityLevel = GetCachedMaterialQualityLevel();
		uint32 FeatureLevelsToCompile = GetFeatureLevelsToCompileForRendering();

		while (FeatureLevelsToCompile != 0)
		{
			const ERHIFeatureLevel::Type FeatureLevel = (ERHIFeatureLevel::Type)FBitSet::GetAndClearNextBit(FeatureLevelsToCompile);
#if WITH_RUNTIME_FEATURE_LEVEL_SWITCH
			// The inactive feature level doesn't matter.
			if (AllowRuntimeFeatureLevelSwitch() && FeatureLevel != GetRuntimeSwitchedFeatureLevel())
			{
				continue;
			}
#endif
			const EShaderPlatform ShaderPlatform = GShaderPlatformForFeatureLevel[FeatureLevel];

			FMaterialResource* CurrentResource = FindMaterialResource(MaterialResources, ShaderPlatform, ActiveQualityLevel, true);
			if (CurrentResource && !CurrentResource->IsGameThreadShaderMapComplete())
			{
				bComplete = false;
				break;
			}
		}
	}
	return bComplete;
}

#if WITH_EDITOR
bool UMaterial::IsCompiling() const
{
	bool bIsCompiling = false;
	if (FApp::CanEverRender())
	{
		const EMaterialQualityLevel::Type ActiveQualityLevel = GetCachedMaterialQualityLevel();
		uint32 FeatureLevelsToCompile = GetFeatureLevelsToCompileForRendering();

		while (FeatureLevelsToCompile != 0)
		{
			const ERHIFeatureLevel::Type FeatureLevel = (ERHIFeatureLevel::Type)FBitSet::GetAndClearNextBit(FeatureLevelsToCompile);
#if WITH_RUNTIME_FEATURE_LEVEL_SWITCH
			// The inactive feature level doesn't matter.
			if (AllowRuntimeFeatureLevelSwitch() && FeatureLevel != GetRuntimeSwitchedFeatureLevel())
			{
				continue;
			}
#endif
			const EShaderPlatform ShaderPlatform = GShaderPlatformForFeatureLevel[FeatureLevel];

			FMaterialResource* CurrentResource = FindMaterialResource(MaterialResources, ShaderPlatform, ActiveQualityLevel, true);
			if (CurrentResource && !CurrentResource->IsCompilationFinished())
			{
				bIsCompiling = true;
				break;
			}
		}
	}
	return bIsCompiling;
}
#endif

FGraphEventArray UMaterial::PrecachePSOs(const FPSOPrecacheVertexFactoryDataList& VertexFactoryDataList, const FPSOPrecacheParams& InPreCacheParams, EPSOPrecachePriority Priority, TArray<FMaterialPSOPrecacheRequestID>& OutMaterialPSORequestIDs)
{
	FGraphEventArray GraphEvents;
	if (FApp::CanEverRender() && MaterialResources.Num() > 0 && (PipelineStateCache::IsPSOPrecachingEnabled() || IsPSOShaderPreloadingEnabled()) && UMaterialInterface::IsDefaultMaterialInitialized())
	{
		EMaterialQualityLevel::Type ActiveQualityLevel = GetCachedMaterialQualityLevel();
		uint32 FeatureLevelsToCompile = GetFeatureLevelsToCompileForRendering();
		while (FeatureLevelsToCompile != 0)
		{
			const ERHIFeatureLevel::Type FeatureLevel = (ERHIFeatureLevel::Type)FBitSet::GetAndClearNextBit(FeatureLevelsToCompile);
#if WITH_RUNTIME_FEATURE_LEVEL_SWITCH
			// Precache time is precious and we shouldn't process the feature level we aren't rendering.
			if (AllowRuntimeFeatureLevelSwitch() && FeatureLevel != GetRuntimeSwitchedFeatureLevel())
			{
				continue;
			}
#endif
			FMaterialResource* MaterialResource = FindMaterialResource(MaterialResources, GetFeatureLevelShaderPlatform_Checked(FeatureLevel), ActiveQualityLevel, true/*bAllowDefaultMaterial*/);
			if (MaterialResource)
			{
#if WITH_RUNTIME_FEATURE_LEVEL_SWITCH
				// RFLS can produce resources without a shader map if it wasn't cooked for that feature level.
				if (MaterialResource->GetGameThreadShaderMap() == nullptr)
				{
					continue;
				}
#endif
				GraphEvents.Append(MaterialResource->CollectPSOs(VertexFactoryDataList, InPreCacheParams, Priority, OutMaterialPSORequestIDs));
			}
		}
	}
	return GraphEvents;
}

void UMaterial::ReleaseResourcesAndMutateDDCKey(const FGuid& TransformationId)
{
	if (TransformationId.IsValid())
	{
		// Combine current guid with the transformation applied.
		StateId.A ^= TransformationId.A;
		StateId.B ^= TransformationId.B;
		StateId.C ^= TransformationId.C;
		StateId.D ^= TransformationId.D;
		
	}
	else
	{
		StateId = FGuid::NewGuid();
	}

	if(FApp::CanEverRender())
	{
		for (FMaterialResource* CurrentResource : MaterialResources)
		{
			CurrentResource->ReleaseShaderMap();
		}

		// Release all resources because we could have changed the quality levels (e.g. in material editor).
		FMaterialResourceDeferredDeletionArray ResourcesToFree = MoveTemp(MaterialResources);
		MaterialResources.Reset();
		FMaterial::DeferredDeleteArray(ResourcesToFree);
	}
}


FMaterialResource* UMaterial::GetMaterialResource(EShaderPlatform InShaderPlatform, EMaterialQualityLevel::Type QualityLevel)
{
	if (QualityLevel == EMaterialQualityLevel::Num)
	{
		QualityLevel = GetCachedMaterialQualityLevel();
	}
	return FindMaterialResource(MaterialResources, InShaderPlatform, QualityLevel, true);
}

const FMaterialResource* UMaterial::GetMaterialResource(EShaderPlatform InShaderPlatform, EMaterialQualityLevel::Type QualityLevel) const
{
	if (QualityLevel == EMaterialQualityLevel::Num)
	{
		QualityLevel = GetCachedMaterialQualityLevel();
	}
	return FindMaterialResource(MaterialResources, InShaderPlatform, QualityLevel, true);
}



void UMaterial::Serialize(FArchive& Ar)
{
	LLM_SCOPE(ELLMTag::Materials);
	SCOPED_LOADTIMER(MaterialSerializeTime);

	Ar.UsingCustomVersion(FRenderingObjectVersion::GUID);
	Ar.UsingCustomVersion(FFortniteMainBranchObjectVersion::GUID);
	Ar.UsingCustomVersion(FUE5MainStreamObjectVersion::GUID);
	Ar.UsingCustomVersion(FUE5ReleaseStreamObjectVersion::GUID);
	Ar.UsingCustomVersion(FFortniteReleaseBranchCustomObjectVersion::GUID);

#if WITH_EDITOR
	if (Ar.IsSaving() && Ar.IsCooking() && ShouldStripUnusedDefaultTextures())
	{
		constexpr bool bKeepProjectPrivateTextures = true;
		StripUnusedDefaultTextures(bKeepProjectPrivateTextures);
	}
#endif

	Super::Serialize(Ar);

	if (Ar.UEVer() >= VER_UE4_PURGED_FMATERIAL_COMPILE_OUTPUTS)
	{
#if WITH_EDITOR
		UE::Materials::GetMaterialCookHost().SerializeInlineShaderMapsForCook(*this, Ar, LoadedMaterialResources);
#else
		UE::MaterialInterface::Private::SerializeInlineShaderMaps(Ar, LoadedMaterialResources, GetFName());
#endif
	}
	else
	{
#if WITH_EDITOR
		FMaterialResource* LegacyResource = AllocateResource();
		LegacyResource->LegacySerialize(Ar);
		StateId = LegacyResource->GetLegacyId();
		delete LegacyResource;
#endif
	}

#if WITH_EDITOR
	GetPartial<FMaterialInterfaceEditorEvents>().SerializeEditor(Ar);
#endif // WITH_EDITOR

	static_assert(MP_MAX == 35, "New material properties must have UE::MaterialBuild::ReorderMaterialAttributeInputs updated for them to ensure that any future reordering of property pins is correctly applied.");

	if (Ar.UEVer() < VER_UE4_MATERIAL_MASKED_BLENDMODE_TIDY)
	{
		// Set based on old value. Real check may not be possible here in cooked builds?
		if (BlendMode == BLEND_Masked && !bIsMasked_DEPRECATED)
		{
			bCanMaskedBeAssumedOpaque = true;
		}
		else
		{
			bCanMaskedBeAssumedOpaque = false;
		}
	}

	if (Ar.IsLoading() && Ar.CustomVer(FRenderingObjectVersion::GUID) < FRenderingObjectVersion::IntroducedMeshDecals)
	{
		if (MaterialDomain == MD_DeferredDecal)
		{
			BlendMode = BLEND_Translucent;
		}
	}

	if (Ar.CustomVer(FRenderingObjectVersion::GUID) >= FRenderingObjectVersion::NaniteForceMaterialUsage)
	{
		bool bForceNaniteUsage = false;
		if (Ar.IsSaving() && Ar.IsCooking() && Ar.IsPersistent() && !Ar.IsObjectReferenceCollector())
		{
			static auto NaniteForceEnableMeshesCVar = IConsoleManager::Get().FindTConsoleVariableDataInt(TEXT("r.Nanite.ForceEnableMeshes"));
			static bool bForceNaniteUsageValue = (NaniteForceEnableMeshesCVar && NaniteForceEnableMeshesCVar->GetValueOnAnyThread() != 0);
			bForceNaniteUsage = bForceNaniteUsageValue;
		}
		Ar << bForceNaniteUsage;
		if (Ar.IsLoading() && bForceNaniteUsage)
		{
			PRAGMA_DISABLE_DEPRECATION_WARNINGS
			bUsedWithNanite = true;
			PRAGMA_ENABLE_DEPRECATION_WARNINGS
		}
	}

	if (Ar.IsLoading() && Ar.CustomVer(FFortniteMainBranchObjectVersion::GUID) < FFortniteMainBranchObjectVersion::NaniteAssemblyMaterialUsage &&
		CVarMaterialAutoEnableNaniteAssemblyUsage.GetValueOnAnyThread())
	{
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		if (bUsedWithNanite && NaniteAssembliesSupported())
		{
			bUsedWithNaniteAssemblies = true;
		}
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}

#if WITH_EDITOR
	if (Ar.IsSaving() && Ar.IsCooking() && Ar.IsPersistent() && !Ar.IsObjectReferenceCollector() && UE::ShaderLibrary::GetShaderLibraryCookHost().NeedsShaderStableKeys(EShaderPlatform::SP_NumPlatforms))
	{
		SaveShaderStableKeys(Ar.CookingTarget());
	}
#endif

#if WITH_EDITORONLY_DATA
	GetPartial<FMaterialInterfaceEditorEvents>().SerializeEditorOnly(Ar);
#endif // WITH_EDITORONLY_DATA

	if (Ar.IsLoading() && Ar.CustomVer(FUE5MainStreamObjectVersion::GUID) < FUE5MainStreamObjectVersion::MaterialTranslucencyPass)
	{
		if (bEnableSeparateTranslucency_DEPRECATED == false)
		{
			TranslucencyPass = MTP_BeforeDOF;
		}
	}

	if (Ar.IsLoading() && Ar.CustomVer(FFortniteMainBranchObjectVersion::GUID) < FFortniteMainBranchObjectVersion::MaterialPixelDepthOffsetMode)
	{
		// All previous material must use the legacy pixel depth offset mode. New material will use the new mode.
		PixelDepthOffsetMode = PDOM_Legacy;
	}

	if (Ar.IsLoading() && Ar.CustomVer(FFortniteMainBranchObjectVersion::GUID) < FFortniteMainBranchObjectVersion::SubsurfaceProfileGuid
		&& SubsurfaceProfiles.IsEmpty() && SubsurfaceProfile)
	{
		// Add the unique legacy profile to the Substrate profile list the first time we load an older asset.
		SubsurfaceProfiles.Add(SubsurfaceProfile);
	}

	if (Ar.IsLoading() && Ar.CustomVer(FFortniteMainBranchObjectVersion::GUID) < FFortniteMainBranchObjectVersion::AddMeshDeformerUsageFlag)
	{
		// Default mesh deformer usage to match the skeletal mesh usage.
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		bUsedWithMeshDeformer = bUsedWithSkeletalMesh;
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}

#if WITH_EDITOR
	if (Ar.IsSaving() && Ar.IsCooking() && ShouldStripUnusedDefaultTextures())
	{
		// Undo textures removal for Multi Platform Cook
		ReferencedDefaultTextures = CachedExpressionData->EditorOnlyData->EditorReferencedDefaultTextures;
	}
#endif
}

void UMaterial::PostDuplicate(bool bDuplicateForPIE)
{
	Super::PostDuplicate(bDuplicateForPIE);

	if (!CVarMaterialsDuplicateVerbatim.GetValueOnAnyThread())
	{
		// Reset the StateId on duplication since it needs to be unique for each material.
		StateId = FGuid::NewGuid();
	}
}

TMap<FGuid, UMaterialInterface*> LightingGuidFixupMap;

void UMaterial::PostLoad()
{
	LLM_SCOPE(ELLMTag::Materials);

	SCOPED_LOADTIMER(MaterialPostLoad);
	TRACE_CPUPROFILER_EVENT_SCOPE(UMaterial::PostLoad);

	Super::PostLoad();

	if (FApp::CanEverRender())
	{
		// Resources can be processed / registered now that we're back on the main thread
		ProcessSerializedInlineShaderMaps(this, LoadedMaterialResources, MaterialResources);
	}
	else
	{
		// Discard all loaded material resources
		for (FMaterialResource& Resource : LoadedMaterialResources)
		{
			Resource.DiscardShaderMap();
		}
	}
	// Empty the list of loaded resources, we don't need it anymore
	LoadedMaterialResources.Empty();

	NaniteOverrideMaterial.FixupLegacySoftReference(this);

#if WITH_EDITORONLY_DATA
	GetPartial<FMaterialInterfaceEditorEvents>().PostLoadEditorOnlyPre();
#endif // WITH_EDITORONLY_DATA

	if (!IsDefaultMaterial())
	{
		AssertDefaultMaterialsPostLoaded();
	}

#if WITH_EDITOR
	if (GIsEditor && GetOuter() == GetTransientPackage() && FCString::Strstr(*GetName(), TEXT("MEStatsMaterial_")))
	{
		bIsMaterialEditorStatsMaterial = true;
	}
#endif // WITH_EDITOR

	if (GetLinkerUEVersion() < VER_UE4_REMOVED_MATERIAL_USED_WITH_UI_FLAG && bUsedWithUI_DEPRECATED == true)
	{
		MaterialDomain = MD_UI;
	}

#if WITH_EDITORONLY_DATA
	GetPartial<FMaterialInterfaceEditorEvents>().PostLoadEditorOnlyExpressions();
#endif // WITH_EDITORONLY_DATA

	// Fixup for legacy materials which didn't recreate the lighting guid properly on duplication
	if (GetLinker() && GetLinker()->UEVer() < VER_UE4_BUMPED_MATERIAL_EXPORT_GUIDS)
	{
		UMaterialInterface** ExistingMaterial = LightingGuidFixupMap.Find(GetLightingGuid());

		if (ExistingMaterial)
		{
			SetLightingGuid();
		}

		LightingGuidFixupMap.Add(GetLightingGuid(), this);
	}

	// Fix the shading model to be valid. Loading a material saved with a shading model that has been removed will yield a MSM_MAX.
	if (ShadingModel == MSM_MAX)
	{
		ShadingModel = MSM_DefaultLit;
	}

	// Take care of loading materials that were not compiled when the shading model field existed
	if (ShadingModel != MSM_FromMaterialExpression)
	{
		ShadingModels = FMaterialShadingModelField(ShadingModel);
	}

	if (DecalBlendMode == DBM_MAX)
	{
		DecalBlendMode = DBM_Translucent;
	}

	if (bUseFullPrecision_DEPRECATED && (FloatPrecisionMode == EMaterialFloatPrecisionMode::MFPM_Half || FloatPrecisionMode == EMaterialFloatPrecisionMode::MFPM_Half_WithShaderParameters))
	{
		FloatPrecisionMode = EMaterialFloatPrecisionMode::MFPM_Full;
		bUseFullPrecision_DEPRECATED = false;
	}

#if !WITH_EDITOR
	// Filter out ShadingModels field to a current platform settings
	FilterOutPlatformShadingModels(GMaxRHIShaderPlatform, ShadingModels);
	// Override material shader model if it was filtered out
	if (!ShadingModels.HasShadingModel(ShadingModel) &&
		(ShadingModel != MSM_FromMaterialExpression || !AllowPerPixelShadingModels(GMaxRHIShaderPlatform)))
	{
		ShadingModel = ShadingModels.GetFirstShadingModel();
	}
#endif

#if WITH_EDITOR
	GetPartial<FMaterialInterfaceEditorEvents>().PostLoadEditorPrePropagate();
#else
	if (!StateId.IsValid())
	{
		// Fixup for some legacy content
		// This path means recompiling every time the material is loaded until it is saved
		StateId = FGuid::NewGuid();
	}
#endif

	// needed for UMaterial as it doesn't have the InitResources() override where this is called
	PropagateDataToMaterialProxy();

#if WITH_EDITOR
	GetPartial<FMaterialInterfaceEditorEvents>().PostLoadEditorPostPropagate();
#endif // WITH_EDITOR

	checkf(CachedExpressionData, TEXT("Missing cached expression data for material, should have been either serialized or created during PostLoad"));

	for (const FMaterialParameterCollectionInfo& CollectionInfo : CachedExpressionData->ParameterCollectionInfos)
	{
		if (CollectionInfo.ParameterCollection)
		{
			CollectionInfo.ParameterCollection->ConditionalPostLoad();
		}
	}

#if WITH_EDITOR
	GetPartial<FMaterialInterfaceEditorEvents>().PostLoadEditorPostCollections();
#endif // WITH_EDITOR

	STAT(double MaterialLoadTime = 0);
	{
		SCOPE_SECONDS_COUNTER(MaterialLoadTime);

		// Don't compile shaders in post load for dev overhead materials.
		if (FApp::CanEverRender() && !bIsMaterialEditorStatsMaterial && GAllowCompilationInPostLoad)
		{
			// Before caching shader resources we have to make sure all referenced textures have been post loaded
			// as we depend on their resources being valid.
			for (UObject* Texture : ReferencedDefaultTextures)
			{
				if (Texture)
				{
					Texture->ConditionalPostLoad();
				}
			}

			const bool bSkipCompilationOnPostLoad = !UE::Materials::GetMaterialBuildHost().IsMaterialMapDDCEnabled();
			if (bSkipCompilationOnPostLoad)
			{
#if WITH_EDITOR
				UE::Materials::IMaterialBuildHost& BuildHost = UE::Materials::GetMaterialBuildHost();
				const bool bAllowPendingActive = BuildHost.AsyncCache_EnterAllowPendingScope();
				ON_SCOPE_EXIT { BuildHost.AsyncCache_LeaveAllowPendingScope(bAllowPendingActive); };
#endif
				CacheResourceShadersForRendering(false, EMaterialShaderPrecompileMode::None);
			}
			else
			{
				CacheResourceShadersForRendering(false);
			}
		}
	}
	INC_FLOAT_STAT_BY(STAT_ShaderCompiling_MaterialLoading, (float)MaterialLoadTime);

#if WITH_RUNTIME_FEATURE_LEVEL_SWITCH
	FinalizeRuntimeFeatureLevelSwitchInlineShaderMaps(MaterialResources);
#endif

#if WITH_EDITOR
	// A shader map still being cached is not available yet, the tracker updates the derived data once it is.
	if (UE::Materials::GetMaterialBuildHost().AsyncCache_DeferShaderMapDerivedData(*this, nullptr))
	{
		return;
	}
#endif

	UpdateShaderMapDerivedData();
}

void UMaterial::UpdateShaderMapDerivedData()
{
	TRACE_CPUPROFILER_EVENT_SCOPE(UMaterial::UpdateShaderMapDerivedData);

#if WITH_EDITOR
	if (GIsEditor && !IsTemplate())
	{
		// Ensure that the ReferencedTextureGuids array is up to date.
		UpdateLightmassTextureTracking();
	}
#endif // WITH_EDITOR

	UE::Materials::GetMaterialHost().PrecachePostLoadPSOs(*this);

	CacheTexturesSamplingInfo();
}

#if WITH_EDITORONLY_DATA
void UMaterial::DeclareConstructClasses(TArray<FTopLevelAssetPath>& OutConstructClasses, const UClass* SpecificSubclass)
{
	Super::DeclareConstructClasses(OutConstructClasses, SpecificSubclass);
	if (const UClass* EditorOnlyDataClass = UE::Materials::GetMaterialEditorOnlyDataHost().GetEditorOnlyDataClass(*GetDefault<UMaterial>()))
	{
		OutConstructClasses.Add(FTopLevelAssetPath(EditorOnlyDataClass));
	}
}
#endif

void UMaterial::DumpDebugInfo(FOutputDevice& OutputDevice) const
{
	for (FMaterialResource* Resource : MaterialResources)
	{
		Resource->DumpDebugInfo(OutputDevice);
	}

#if WITH_EDITOR
	UE::Materials::GetMaterialCookHost().DumpCookedMaterialResourcesDebugInfo(*this, OutputDevice);
#endif
}

TObjectPtr<UObject> UMaterial::GetDefaultTextureAtIdx(const int32 InIdx, TMicRecursionGuard RecursionGuard)
{
	const TArrayView<const TObjectPtr<UObject>> UsedDefaultTextures = GetReferencedTextures();

	if (!UsedDefaultTextures.IsValidIndex(InIdx))
	{
		static bool bWarnedOnce = false;
		if (!bWarnedOnce)
		{
			UE_LOGF(LogMaterial, Warning, "%ls: Requesting an invalid TextureIndex! (%u / %u)", *GetName(), InIdx, UsedDefaultTextures.Num());
			bWarnedOnce = true;
		}
		return nullptr;
	}

	return UsedDefaultTextures[InIdx];
}

void UMaterial::SaveShaderStableKeys(const class ITargetPlatform* TP)
{
#if WITH_EDITOR
	FStableShaderKeyAndValue SaveKeyVal;
	SaveKeyVal.ClassNameAndObjectPath.SetCompactFullNameFromObject(this);
	SaveShaderStableKeysInner(TP, SaveKeyVal);
#endif
}

void UMaterial::SaveShaderStableKeysInner(const class ITargetPlatform* TP, const FStableShaderKeyAndValue& InSaveKeyVal)
{
#if WITH_EDITOR
	UE::Materials::GetMaterialCookHost().Material_SaveShaderStableKeysInner(*this, TP, InSaveKeyVal);
#endif
}

#if WITH_EDITOR
void UMaterial::GetShaderTypes(EShaderPlatform ShaderPlatform, const ITargetPlatform* TargetPlatform, TArray<FDebugShaderTypeInfo>& OutShaderInfo)
{
	TArray<FMaterialResource*> NewResourcesToCache;
	GetNewResources(ShaderPlatform, NewResourcesToCache);

	FPlatformTypeLayoutParameters LayoutParams;
	LayoutParams.InitializeForPlatform(TargetPlatform);

	for (FMaterialResource* Resource : NewResourcesToCache)
	{
		Resource->GetShaderTypes(LayoutParams, OutShaderInfo, FConservativeShaderParameters(Resource));
		delete Resource;
	}

	NewResourcesToCache.Empty();
}

void UMaterial::AppendCompileStateDebugInfo(FStringBuilderBase& OutDebugInfo) const
{
	UE::Materials::GetMaterialCookHost().Material_AppendCompileStateDebugInfo(*this, OutDebugInfo);
}
#endif // WITH_EDITOR

bool UMaterial::IsPropertyConnected(EMaterialProperty Property) const
{
	return GetCachedExpressionData().IsPropertyConnected(Property);
}

bool UMaterial::HasBaseColorConnected() const
{
	return IsPropertyConnected(MP_BaseColor);
}

bool UMaterial::HasRoughnessConnected() const
{
	return IsPropertyConnected(MP_Roughness);
}

bool UMaterial::HasAmbientOcclusionConnected() const
{
	return IsPropertyConnected(MP_AmbientOcclusion);
}

bool UMaterial::HasNormalConnected() const
{
	return IsPropertyConnected(MP_Normal);
}

bool UMaterial::HasSpecularConnected() const
{
	return IsPropertyConnected(MP_Specular);
}

bool UMaterial::HasMetallicConnected() const
{
	return IsPropertyConnected(MP_Metallic);
}

bool UMaterial::HasEmissiveColorConnected() const
{
	return IsPropertyConnected(MP_EmissiveColor);
}

bool UMaterial::HasAnisotropyConnected() const
{
	return IsPropertyConnected(MP_Anisotropy);
}

bool UMaterial::HasSurfaceThicknessConnected() const
{
	return IsPropertyConnected(MP_SurfaceThickness);
}

bool UMaterial::HasSubstrateFrontMaterialConnected() const
{
	return IsPropertyConnected(MP_FrontMaterial);
}

bool UMaterial::HasVertexPositionOffsetConnected() const
{
	return IsPropertyConnected(MP_WorldPositionOffset);
}

bool UMaterial::HasDisplacementConnected() const
{
	return IsPropertyConnected(MP_Displacement);
}

bool UMaterial::HasPixelDepthOffsetConnected() const
{
	return IsPropertyConnected(MP_PixelDepthOffset);
}

void UMaterial::PropagateDataToMaterialProxy()
{
	UpdateMaterialRenderProxy(*DefaultMaterialInstance);
}



#if WITH_EDITOR
void UMaterial::BeginCacheForCookedPlatformData(const ITargetPlatform* TargetPlatform)
{
	UE::Materials::GetMaterialCookHost().Material_BeginCacheForCookedPlatformData(*this, TargetPlatform);
}

bool UMaterial::IsCachedCookedPlatformDataLoaded(const ITargetPlatform* TargetPlatform)
{
	return UE::Materials::GetMaterialCookHost().Material_IsCachedCookedPlatformDataLoaded(*this, TargetPlatform);
}

void UMaterial::ClearCachedCookedPlatformData(const ITargetPlatform* TargetPlatform)
{
	UE::Materials::GetMaterialCookHost().Material_ClearCachedCookedPlatformData(*this, TargetPlatform);
}

void UMaterial::ClearAllCachedCookedPlatformData()
{
	UE::Materials::GetMaterialCookHost().Material_ClearAllCachedCookedPlatformData(*this);
}

bool UMaterial::CanEditChange(const FProperty* InProperty) const
{
	return UE::Materials::GetMaterialBuildHost().Material_CanEditChange(*this, InProperty);
}

bool UMaterial::Modify(bool bAlwaysMarkDirty)
{
	if (UObject* EditorOnly = UE::Materials::GetMaterialEditorOnlyDataHost().GetEditorOnlyDataObject(*this))
	{
		EditorOnly->Modify(bAlwaysMarkDirty);
	}
	return Super::Modify(bAlwaysMarkDirty);
}

void UMaterial::PreEditChange(FProperty* PropertyThatChanged)
{
	// Cancel rather than finish caches still pending after PostLoad: this can be called after the change, e.g. by
	// UMaterialExpression::PostEditChangeProperty. See FMaterialAsyncCacheTracker::CancelForEdit.
	UE::Materials::GetMaterialBuildHost().AsyncCache_CancelForEdit(*this);

	Super::PreEditChange(PropertyThatChanged);
}

void UMaterial::PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent)
{
	UE::Materials::GetMaterialBuildHost().Material_PostEditChangeProperty(*this, PropertyChangedEvent);
}
#endif // WITH_EDITOR

void UMaterial::BeginDestroy()
{
	TArray<TRefCountPtr<FMaterialResource>> ResourcesToDestroy;
	for (FMaterialResource* Resource : MaterialResources)
	{
		Resource->SetOwnerBeginDestroyed();
		if (Resource->PrepareDestroy_GameThread())
		{
			ResourcesToDestroy.Add(Resource);
		}
	}

	Super::BeginDestroy();

	if (DefaultMaterialInstance || ResourcesToDestroy.Num() > 0)
	{
		ReleasedByRT = false;

		ENQUEUE_RENDER_COMMAND(BeginDestroyCommand)(
			[ResourcesToDestroy = MoveTemp(ResourcesToDestroy), this](FRHICommandListImmediate& RHICmdList) mutable
		{
			FMaterialRenderProxy* LocalResource = DefaultMaterialInstance;
			if (LocalResource)
			{
				LocalResource->MarkForGarbageCollection();
				LocalResource->ReleaseResource();
			}

			for (FMaterialResource* Resource : ResourcesToDestroy)
			{
				Resource->PrepareDestroy_RenderThread();
			}

			// Release the references before assigning the bool below.
			ResourcesToDestroy.Empty();

			// And remove from deferred uniform expression cache queue if it's in that
			if (bCachingUniformExpressions)
			{
				LocalResource->CancelCacheUniformExpressions();
				bCachingUniformExpressions = false;
			}

			ReleasedByRT = true;
		});
	}
}

bool UMaterial::IsReadyForFinishDestroy()
{
	bool bReady = Super::IsReadyForFinishDestroy();

	return bReady && ReleasedByRT;
}

void UMaterial::ReleaseResources()
{
	for (FMaterialResource* Resource : MaterialResources)
	{
		delete Resource;
	}
	MaterialResources.Empty();
	
#if WITH_EDITOR
	if (!GExitPurge)
	{
		ClearAllCachedCookedPlatformData();
	}
#endif
	if (DefaultMaterialInstance)
	{
		DefaultMaterialInstance->GameThread_Destroy();
		DefaultMaterialInstance = nullptr;
	}
}

void UMaterial::FinishDestroy()
{
	ReleaseResources();

	Super::FinishDestroy();
}

void UMaterial::GetResourceSizeEx(FResourceSizeEx& CumulativeResourceSize)
{
	Super::GetResourceSizeEx(CumulativeResourceSize);

	if (DefaultMaterialInstance)
	{
		CumulativeResourceSize.AddDedicatedSystemMemoryBytes(sizeof(FDefaultMaterialInstance));
	}

	for (FMaterialResource* CurrentResource : MaterialResources)
	{
		CurrentResource->GetResourceSizeEx(CumulativeResourceSize);
	}
}

void UMaterial::AddReferencedObjects(UObject* InThis, FReferenceCollector& Collector)
{
	UMaterial* This = CastChecked<UMaterial>(InThis);

	for (FMaterialResource* CurrentResource : This->MaterialResources)
	{
		CurrentResource->AddReferencedObjects(Collector);
	}

#if WITH_EDITOR
	UE::Materials::GetMaterialCookHost().AddCookedMaterialResourceReferences(*This, Collector);
#endif

#if WITH_EDITORONLY_DATA
	UE::Materials::GetMaterialBuildHost().Material_AddBuildDataReferencedObjects(*This, Collector);
#endif

	Super::AddReferencedObjects(This, Collector);
}

bool UMaterial::CanBeClusterRoot() const 
{
	return true;
}

void UMaterial::GetAssetRegistryTags(FAssetRegistryTagsContext Context) const
{
	Super::GetAssetRegistryTags(Context);
}

#if WITH_EDITOR
void UMaterial::CancelOutstandingCompilation()
{
	for (int32 ShaderPlatformIndex = 0; ShaderPlatformIndex < EShaderPlatform::SP_NumPlatforms; ++ShaderPlatformIndex)
	{
		if (FMaterialResource* Res = GetMaterialResource((EShaderPlatform)ShaderPlatformIndex))
		{
			Res->CancelCompilation();
		}
	}
}
#endif



bool UMaterial::UpdateLightmassTextureTracking()
{
#if WITH_EDITORONLY_DATA
	return GetPartial<FMaterialInterfaceExtension>().UpdateLightmassTextureTracking();
#else
	return false;
#endif
}

#if WITH_EDITOR
bool UMaterial::GetTexturesInPropertyChain(EMaterialProperty InProperty, TArray<UTexture*>& OutTextures,
	TArray<FName>* OutTextureParamNames, struct FStaticParameterSet* InStaticParameterSet,
	ERHIFeatureLevel::Type InFeatureLevel, EMaterialQualityLevel::Type InQuality)
{
	return GetPartial<FMaterialInterfaceExtension>().GetTexturesInPropertyChain(InProperty, OutTextures, OutTextureParamNames, InStaticParameterSet, InFeatureLevel, InQuality);
}

void UMaterial::NotifyCompilationFinished(UMaterialInterface* Material)
{
	UMaterial::OnMaterialCompilationFinished().Broadcast(Material);
}

void UMaterial::ForceRecompileForRendering(EMaterialShaderPrecompileMode CompileMode)
{
	UpdateCachedExpressionData();
	CacheResourceShadersForRendering(false, CompileMode);
}

bool UMaterial::TryGetUsedTexturesInCookCache(TArray<TObjectPtr<UObject>>& OutTextures)
{
	OutTextures.Empty();
	const FMaterialCachedExpressionData& UsedCachedData = GetCachedExpressionData();
	TArray<const FMaterialResource*, TInlineAllocator<4>> MatchedResources = GetCookedCacheMaterialResources();

	for (const FMaterialResource* CurrentResource : MatchedResources)
	{
		const FMaterialUniformView CurrentSet = CurrentResource->GetUniforms();

		for (int32 TypeIdx = 0; TypeIdx < NumMaterialTextureParameterTypes; ++TypeIdx)
		{
			for (int32 TextureIdx = 0; TextureIdx < CurrentSet.GetNumTextures((EMaterialTextureParameterType)TypeIdx); ++TextureIdx)
			{
				const FMaterialTextureParameterInfo& Parameter = CurrentSet.GetTextureParameter((EMaterialTextureParameterType)TypeIdx, TextureIdx);
				OutTextures.AddUnique(UsedCachedData.EditorOnlyData->EditorReferencedDefaultTextures[Parameter.TextureIndex]);
			}
		}
	}

	const bool bValidCompilationOutput = MatchedResources.Num() > 0;
	return bValidCompilationOutput;
}

UMaterial::FMaterialCompilationFinished UMaterial::MaterialCompilationFinishedEvent;
UMaterial::FMaterialCompilationFinished& UMaterial::OnMaterialCompilationFinished()
{
	return MaterialCompilationFinishedEvent;
}
#endif // WITH_EDITOR

/**
 * Lists all materials that read from scene color.
 */
static void ListSceneColorMaterials()
{
	int32 NumSceneColorMaterials = 0;

	UMaterialInterface::IterateOverActiveFeatureLevels([&](ERHIFeatureLevel::Type FeatureLevel) 
	{
		FString FeatureLevelName;
		GetFeatureLevelName(FeatureLevel, FeatureLevelName);

		for (TObjectIterator<UMaterialInterface> It(/*AdditionalExclusionFlags = */RF_ClassDefaultObject, /*InInternalExclusionFlags = */EInternalObjectFlags::Garbage); It; ++It)
		{
			UMaterialInterface* Mat = *It;
			const FMaterial* MatRes = Mat->GetRenderProxy()->GetMaterialNoFallback(FeatureLevel);
			if (MatRes && MatRes->RequiresSceneColorCopy_GameThread())
			{
				UMaterial* BaseMat = Mat->GetMaterial();
				UE_LOGF(LogConsoleResponse, Display, "[TransPass=%d][FeatureLevel=%ls] %ls",
					BaseMat ? (int32)BaseMat->TranslucencyPass : (int32)MTP_MAX,
					*FeatureLevelName,
					*Mat->GetPathName()
					);
				NumSceneColorMaterials++;
			}
		}
	});
	UE_LOGF(LogConsoleResponse,Display,"%d loaded materials read from scene color.",NumSceneColorMaterials);
}

static FAutoConsoleCommand CmdListSceneColorMaterials(
	TEXT("r.ListSceneColorMaterials"),
	TEXT("Lists all materials that read from scene color."),
	FConsoleCommandDelegate::CreateStatic(ListSceneColorMaterials)
	);

float UMaterial::GetOpacityMaskClipValue() const
{
	return OpacityMaskClipValue;
}

bool UMaterial::GetCastDynamicShadowAsMasked() const
{
	return bCastDynamicShadowAsMasked;
}

EBlendMode UMaterial::GetBlendMode() const
{
	if (EBlendMode(BlendMode) == BLEND_Masked)
	{
		if (bCanMaskedBeAssumedOpaque)
		{
			return BLEND_Opaque;
		}
		else
		{
			return BLEND_Masked;
		}
	}
	else
	{
		if (GetShadingModels() == MSM_ThinTranslucent && !HasSubstrateFrontMaterialConnected() && Substrate::IsHiddenMaterialAssetConversionEnabled())
		{
			// Set the correct blend mode when using Substrate hidden conversion for thin translucent materials. Only when the FrontMaterial is not pluggedin.
			return BLEND_TranslucentColoredTransmittance;
		}
		return BlendMode;
	}
}

FMaterialShadingModelField UMaterial::GetShadingModels() const
{
	switch (MaterialDomain)
	{
		case MD_Surface:
		case MD_Volume:
			return ShadingModels;
		case MD_DeferredDecal:
		case MD_RuntimeVirtualTexture:
			return MSM_DefaultLit;

		// Post process and light function materials must be rendered with the unlit model.
		case MD_PostProcess:
		case MD_LightFunction:
		case MD_UI:
			return MSM_Unlit;

		default:
			checkNoEntry();
			return MSM_Unlit;
	}
}

ETranslucencyLightingMode UMaterial::GetTranslucencyLightingMode() const
{
	return TranslucencyLightingMode;
}

bool UMaterial::IsShadingModelFromMaterialExpression() const
{
	return ShadingModel == MSM_FromMaterialExpression;
}

bool UMaterial::IsTwoSided() const
{
	return TwoSided != 0;
}

bool UMaterial::IsThinSurface() const
{
	return bIsThinSurface != 0;
}

bool UMaterial::IsDitheredLODTransition() const
{
	return DitheredLODTransition != 0;
}

bool UMaterial::IsTranslucencyWritingCustomDepth() const
{
	return AllowTranslucentCustomDepthWrites != 0 && IsTranslucentBlendMode(GetBlendMode());
}

bool UMaterial::IsTranslucencyWritingVelocity() const
{
	return bOutputTranslucentVelocity && IsTranslucentBlendMode(GetBlendMode());
}

bool UMaterial::IsTranslucencyVelocityFromDepth() const
{
	return bIsTranslucencyVelocityFromDepth;
}

bool UMaterial::IsTranslucencyWritingFrontLayerTransparency() const
{
	return IsTranslucentBlendMode(GetBlendMode())
		&& (TranslucencyLightingMode == TLM_Surface || TranslucencyLightingMode == TLM_SurfacePerPixelLighting) 
		&& bAllowFrontLayerTranslucency;
}

bool UMaterial::IsMasked() const
{
	return IsMaskedBlendMode(GetBlendMode()) || (IsTranslucentOnlyBlendMode(GetBlendMode()) && GetCastDynamicShadowAsMasked());
}

bool UMaterial::IsDeferredDecal() const
{
	return MaterialDomain == MD_DeferredDecal;
}

bool UMaterial::IsUIMaterial() const
{
	return MaterialDomain == MD_UI;
}

bool UMaterial::IsPostProcessMaterial() const
{
	return MaterialDomain == MD_PostProcess;
}

bool UMaterial::IsLightFunctionMaterial() const
{
	return MaterialDomain == MD_LightFunction;
}

bool UMaterial::IsPostProcessMaterialOutputingAlpha() const
{
	return UMaterial::IsPostProcessMaterial() && (BlendableOutputAlpha || BlendableLocation == BL_TranslucencyAfterDOF);
}

bool UMaterial::WritesToRuntimeVirtualTexture() const
{
	return GetCachedExpressionData().bHasRuntimeVirtualTextureOutput;
}

bool UMaterial::HasMeshPaintTexture() const
{
	return GetCachedExpressionData().bHasMeshPaintTexture;
}

bool UMaterial::HasVertexInterpolator() const
{
	return GetCachedExpressionData().bHasVertexInterpolator;
}

bool UMaterial::HasCustomizedUVs() const
{
	return GetCachedExpressionData().bHasCustomizedUVs;
}

bool UMaterial::HasCustomPrimitiveData() const
{
	const FMaterialCachedExpressionData& CachedData = GetCachedExpressionData();
	for (int32 Index : CachedData.ScalarPrimitiveDataIndexValues)
	{
		if (Index != INDEX_NONE)
		{
			return true;
		}
	}
	for (int32 Index : CachedData.VectorPrimitiveDataIndexValues)
	{
		if (Index != INDEX_NONE)
		{
			return true;
		}
	}
	return false;
}

bool UMaterial::CastsRayTracedShadows() const
{
	return bCastRayTracedShadows;
}

bool UMaterial::IsTessellationEnabled() const
{
	return bEnableTessellation;
}

FDisplacementScaling UMaterial::GetDisplacementScaling() const
{
	return DisplacementScaling;
}

bool UMaterial::IsDisplacementFadeEnabled() const
{
	return bEnableDisplacementFade;
}

FDisplacementFadeRange UMaterial::GetDisplacementFadeRange() const
{
	return DisplacementFadeRange;
}

float UMaterial::GetMaxWorldPositionOffsetDisplacement() const
{
	return MaxWorldPositionOffsetDisplacement;
}

bool UMaterial::ShouldAlwaysEvaluateWorldPositionOffset() const
{
	return bAlwaysEvaluateWorldPositionOffset;
}

bool UMaterial::HasPixelAnimation() const
{
	return bHasPixelAnimation;
}

bool UMaterial::HasSubstrateRoughnessTracking() const
{
	return bSubstrateRoughnessTracking;
}

bool UMaterial::IsCompatibleWithLumenCardSharing() const
{
	return bCompatibleWithLumenCardSharing;
}

bool UMaterial::IsMobileSeparateTranslucencyEnabled() const
{
	return bEnableMobileSeparateTranslucency && !IsUIMaterial() && !IsDeferredDecal();
}

void UMaterial::SetShadingModel(EMaterialShadingModel NewModel)
{
	ensure(ShadingModel < MSM_NUM);
	ShadingModel = NewModel;
	ShadingModels = FMaterialShadingModelField(ShadingModel);
}

// This is used to list the supported properties (i.e. when Substrate is enabled/disabled)
bool UMaterial::IsPropertySupported(EMaterialProperty InProperty) const
{
	bool bSupported = true;

	if (Substrate::IsSubstrateEnabled() && !Substrate::IsHiddenMaterialAssetConversionEnabled())
	{
		bSupported = false;
		switch (InProperty)
		{
		case MP_Refraction:
		case MP_Opacity:	// For Substrate, this is only use for premultiply alpha blending where throughput applied to the background can be overriden.
		case MP_OpacityMask:
		case MP_AmbientOcclusion:
		case MP_WorldPositionOffset:
		case MP_Displacement:
		case MP_PixelDepthOffset:
		case MP_SurfaceThickness:
		case MP_FrontMaterial:
			bSupported = true;
			break;
		case MP_MaterialAttributes:
			bSupported = bUseMaterialAttributes;
			break;
		}

		if (InProperty >= MP_CustomizedUVs0 && InProperty <= MP_CustomizedUVs7)
		{
			// When bUseMaterialAttributes is enabled all MP_CustomizedUVs are valid to match legacy behavior
			bSupported = bUseMaterialAttributes || (InProperty - MP_CustomizedUVs0) < NumCustomizedUVs ;
		}
	}
	return bSupported;
}

bool UMaterial::IsPropertyRelevantForMobile(EMaterialProperty InProperty)
{
	using namespace MaterialImpl;

	for (FMobileProperty MobileProperty : GMobileRelevantMaterialProperties)
	{
		if (MobileProperty.Property == InProperty)
		{
			return true;
		}
	}
	return false;
}

bool UMaterial::IsPropertyActiveInternal(EMaterialProperty InProperty,
	EMaterialDomain Domain,
	EBlendMode BlendMode,
	FMaterialShadingModelField ShadingModels,
	ETranslucencyLightingMode TranslucencyLightingMode,
	ERefractionMode RefractionMethod,
	bool bIsTessellationEnabled,
	bool bBlendableOutputAlpha,
	bool bUsesDistortion,
	bool bUsesShadingModelFromMaterialExpression,
	bool bIsTranslucencyWritingVelocity,
	bool bIsThinSurface,
	bool bIsSupported,
	bool bFrontMaterialIsConnected)
{
	const bool bSubstrateEnabled = Substrate::IsSubstrateEnabled();
	const bool bSubstrateHiddenConversion = Substrate::IsHiddenMaterialAssetConversionEnabled();
	const bool bShowAsSubstrate = bSubstrateEnabled && (!bSubstrateHiddenConversion || bFrontMaterialIsConnected);

	if (bSubstrateEnabled && bSubstrateHiddenConversion && InProperty == MP_FrontMaterial)
	{
		return true; // If hidden conversion, always enable FrontMaterial in case we want to plug a Substrate material in there.
	}

	const bool bSubstrateOpacityOverrideAllowed = BlendMode == BLEND_AlphaComposite; // Should we always have it enabled to be able to be plugged in an fed when blend mode is toggled later on a material instance?

	if (Domain == MD_PostProcess)
	{
		if (bShowAsSubstrate)
		{
			return InProperty == MP_FrontMaterial || (InProperty == MP_Opacity && bSubstrateOpacityOverrideAllowed);
		}
		else
		{
			return InProperty == MP_EmissiveColor || (bBlendableOutputAlpha && InProperty == MP_Opacity);
		}
	}
	else if (Domain == MD_LightFunction)
	{
		// light functions should already use MSM_Unlit but we also we don't want WorldPosOffset
		if (bShowAsSubstrate)
		{
			return InProperty == MP_FrontMaterial;
		}
		else
		{
			return InProperty == MP_EmissiveColor;
		}
	}
	else if (Domain == MD_DeferredDecal)
	{
		if (bShowAsSubstrate)
		{
			return InProperty == MP_FrontMaterial
				|| InProperty == MP_WorldPositionOffset
				|| InProperty == MP_AmbientOcclusion
				|| (InProperty == MP_Opacity && bSubstrateOpacityOverrideAllowed);
		}
		else if (InProperty >= MP_CustomizedUVs0 && InProperty <= MP_CustomizedUVs7)
		{
			return true;
		}
		else if (InProperty == MP_MaterialAttributes)
		{
			// todo: MaterialAttruibutes would not return true, should it? Why we don't check for the checkbox in the material
			return true;
		}
		else if (InProperty == MP_WorldPositionOffset)
		{
			// Note: DeferredDecals don't support this but MeshDecals do
			return true;
		}

		if (BlendMode == BLEND_Translucent)
		{
			return InProperty == MP_EmissiveColor
				|| InProperty == MP_Normal
				|| InProperty == MP_Metallic
				|| InProperty == MP_Specular
				|| InProperty == MP_BaseColor
				|| InProperty == MP_Roughness
				|| InProperty == MP_Opacity
				|| InProperty == MP_AmbientOcclusion;
		}
		else if (BlendMode == BLEND_AlphaComposite)
		{
			// AlphaComposite decals never write normal.
			return InProperty == MP_EmissiveColor
				|| InProperty == MP_Metallic
				|| InProperty == MP_Specular
				|| InProperty == MP_BaseColor
				|| InProperty == MP_Roughness
				|| InProperty == MP_Opacity;
		}
		else if (BlendMode == BLEND_Modulate)
		{
			return InProperty == MP_EmissiveColor
				|| InProperty == MP_Normal
				|| InProperty == MP_Metallic
				|| InProperty == MP_Specular
				|| InProperty == MP_BaseColor
				|| InProperty == MP_Roughness
				|| InProperty == MP_Opacity;
		}
		else
		{
			return false;
		}
	}
	else if (Domain == MD_Volume)
	{
		if (bShowAsSubstrate)
		{
			return InProperty == MP_FrontMaterial;
		}
		return InProperty == MP_EmissiveColor
			|| InProperty == MP_SubsurfaceColor
			|| InProperty == MP_BaseColor
			|| InProperty == MP_AmbientOcclusion;
	}
	else if (Domain == MD_UI)
	{
		if (bShowAsSubstrate)
		{
			return InProperty == MP_FrontMaterial
				|| (InProperty == MP_WorldPositionOffset)
				|| (InProperty == MP_OpacityMask && IsMaskedBlendMode(BlendMode))
				|| (InProperty == MP_Opacity && bSubstrateOpacityOverrideAllowed)
				|| (InProperty >= MP_CustomizedUVs0 && InProperty <= MP_CustomizedUVs7);
		}
		else
		{
			return InProperty == MP_EmissiveColor
				|| (InProperty == MP_WorldPositionOffset)
				|| (InProperty == MP_OpacityMask && IsMaskedBlendMode(BlendMode))
				|| (InProperty == MP_Opacity && IsTranslucentBlendMode(BlendMode) && BlendMode != BLEND_Modulate)
				|| (InProperty >= MP_CustomizedUVs0 && InProperty <= MP_CustomizedUVs7);
		}
	}

	// Now processing MD_Surface

	const bool bIsTranslucentBlendMode = IsTranslucentBlendMode(BlendMode);
	const bool bIsNonDirectionalTranslucencyLightingMode = TranslucencyLightingMode == TLM_VolumetricNonDirectional || TranslucencyLightingMode == TLM_VolumetricPerVertexNonDirectional;
	const bool bIsVolumetricTranslucencyLightingMode = TranslucencyLightingMode == TLM_VolumetricNonDirectional
		|| TranslucencyLightingMode == TLM_VolumetricDirectional
		|| TranslucencyLightingMode == TLM_VolumetricPerVertexNonDirectional
		|| TranslucencyLightingMode == TLM_VolumetricPerVertexDirectional;
	
	bool Active = true;

	if (bShowAsSubstrate)
	{
		Active = false;
		if (bIsSupported)
		{
			switch (InProperty)
			{
			case MP_Refraction:
				Active = (bIsTranslucentBlendMode && !IsAlphaHoldoutBlendMode(BlendMode) && !IsModulateBlendMode(BlendMode) && bUsesDistortion && RefractionMethod != RM_IndexOfRefractionFromF0) || ShadingModels.HasShadingModel(MSM_SingleLayerWater);
				break;
			case MP_Opacity:
				// Opacity is used as alpha override for alpha composite blending. 
				Active = bSubstrateOpacityOverrideAllowed;
				break;
			case MP_OpacityMask:
				Active = IsMaskedBlendMode(BlendMode);
				break;
			case MP_AmbientOcclusion:
				Active = ShadingModels.IsLit();
				break;
			case MP_WorldPositionOffset:
				Active = true;
				break;
			case MP_Displacement:
				Active = bIsTessellationEnabled;
				break;
			case MP_PixelDepthOffset:
				Active = (!bIsTranslucentBlendMode) || (bIsTranslucencyWritingVelocity);
				break;
			case MP_SurfaceThickness:
				Active = bIsThinSurface;
				break;
			case MP_FrontMaterial:
				Active = true;
				break;
			case MP_MaterialAttributes:
				Active = true;
				break;
			}

			if (InProperty >= MP_CustomizedUVs0 && InProperty <= MP_CustomizedUVs7)
			{
				Active = true;
			}
		}
	}
	else
	{
		switch (InProperty)
		{
		case MP_DiffuseColor:
		case MP_SpecularColor:
			Active = false;
			break;
		case MP_Refraction:
			Active = (bIsTranslucentBlendMode && !IsAlphaHoldoutBlendMode(BlendMode) && !IsModulateBlendMode(BlendMode) && bUsesDistortion && RefractionMethod != RM_IndexOfRefractionFromF0) || ShadingModels.HasShadingModel(MSM_SingleLayerWater);
			break;
		case MP_Opacity:
			Active = (bIsTranslucentBlendMode && !IsModulateBlendMode(BlendMode)) || ShadingModels.HasShadingModel(MSM_SingleLayerWater);
			if (IsSubsurfaceShadingModel(ShadingModels))
			{
				Active = true;
			}
			break;
		case MP_OpacityMask:
			Active = IsMaskedBlendMode(BlendMode);
			break;
		case MP_BaseColor:
		case MP_AmbientOcclusion:
			Active = ShadingModels.IsLit();
			break;
		case MP_Specular:
		case MP_Roughness:
			Active = ShadingModels.IsLit() && (!bIsTranslucentBlendMode || !bIsVolumetricTranslucencyLightingMode);
			break;
		case MP_Anisotropy:
			Active = ShadingModels.HasAnyShadingModel({ MSM_DefaultLit, MSM_ClearCoat }) && (!bIsTranslucentBlendMode || !bIsVolumetricTranslucencyLightingMode);
			break;
		case MP_Metallic:
			// Subsurface models store opacity in place of Metallic in the GBuffer
			Active = ShadingModels.IsLit() && (!bIsTranslucentBlendMode || !bIsVolumetricTranslucencyLightingMode);
			break;
		case MP_Normal:
			Active = (ShadingModels.IsLit() && (!bIsTranslucentBlendMode || !bIsNonDirectionalTranslucencyLightingMode)) || bUsesDistortion;
			break;
		case MP_Tangent:
			Active = ShadingModels.HasAnyShadingModel({ MSM_DefaultLit, MSM_ClearCoat }) && (!bIsTranslucentBlendMode || !bIsVolumetricTranslucencyLightingMode);
			break;
		case MP_SubsurfaceColor:
			Active = ShadingModels.HasAnyShadingModel({ MSM_Subsurface, MSM_PreintegratedSkin, MSM_TwoSidedFoliage, MSM_Cloth });
			break;
		case MP_CustomData0:
			Active = ShadingModels.HasAnyShadingModel({ MSM_ClearCoat, MSM_Hair, MSM_Cloth, MSM_Eye, MSM_SubsurfaceProfile });
			break;
		case MP_CustomData1:
			Active = ShadingModels.HasAnyShadingModel({ MSM_ClearCoat, MSM_Eye });
			break;
		case MP_EmissiveColor:
			// Emissive is always active, even for light functions and post process materials, 
			// but not for AlphaHoldout
			Active = !IsAlphaHoldoutBlendMode(BlendMode);
			break;
		case MP_WorldPositionOffset:
			Active = true;
			break;
		case MP_Displacement:
			Active = bIsTessellationEnabled;
			break;
		case MP_PixelDepthOffset:
			Active = (!bIsTranslucentBlendMode) || (bIsTranslucencyWritingVelocity);
			break;
		case MP_ShadingModel:
			Active = bUsesShadingModelFromMaterialExpression;
			break;
		case MP_SurfaceThickness:
			Active = false; // Only shown when material is Shown as Substrate (e.g., with FrontMaterial connected)
			break;
		case MP_FrontMaterial:
			{
				Active = bSubstrateHiddenConversion;
				break;
			}
		case MP_MaterialAttributes:
		default:
			Active = true;
			break;
		}
	}
	return Active;
}

bool UMaterial::IsPropertyActive(EMaterialProperty InProperty) const
{
	return IsPropertyActiveInDerived(InProperty, this);
}



bool UMaterial::IsPropertyActiveInDerived(EMaterialProperty InProperty, const UMaterialInterface* DerivedMaterial) const
{
	bool bFrontMaterialConnected = false;
#if WITH_EDITORONLY_DATA
	bFrontMaterialConnected = GetPartial<FMaterialInterfaceExtension>().IsFrontMaterialConnected(!bUseMaterialAttributes);
#endif
	return IsPropertyActiveInternal(InProperty,
		MaterialDomain,
		DerivedMaterial->GetBlendMode(),
		DerivedMaterial->GetShadingModels(),
		DerivedMaterial->GetTranslucencyLightingMode(),
		RefractionMethod,
		DerivedMaterial->IsTessellationEnabled(),
		IsPostProcessMaterialOutputingAlpha(),
		bUsesDistortion,
		DerivedMaterial->IsShadingModelFromMaterialExpression(),
		IsTranslucencyWritingVelocity(),
		IsThinSurface(),
		IsPropertySupported(InProperty),
		bFrontMaterialConnected);
}

void UMaterial::GetLightingGuidChain(bool bIncludeTextures, TArray<FGuid>& OutGuids) const
{
#if WITH_EDITORONLY_DATA
	if (bIncludeTextures)
	{
		FinishPendingShaderMaps();
		GetPartial<FMaterialInterfaceEditorEvents>().AppendReferencedTextureGuids(OutGuids);
	}

	OutGuids.Add(StateId);
	Super::GetLightingGuidChain(bIncludeTextures, OutGuids);
#endif
}

#if WITH_EDITOR
uint32 UMaterial::ComputeAllStateCRC() const
{
	uint32 CRC = Super::ComputeAllStateCRC();
	// TODO: Find a way to avoid invalidating StateID on changes that can't affect computation, like repositioning nodes in the material graph.
	CRC = FCrc::TypeCrc32(StateId, CRC);
	return CRC;
}
#endif // WITH_EDITOR

#undef LOCTEXT_NAMESPACE
