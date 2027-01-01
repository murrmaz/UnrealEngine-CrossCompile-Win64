// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Materials/MaterialInstance.h"

#include "Async/SharedLock.h"
#include "Async/UniqueLock.h"
#include "Curves/CurveLinearColor.h"
#include "Curves/CurveLinearColorAtlas.h"
#include "DataDrivenShaderPlatformInfo.h"
#include "Engine/Font.h"
#include "Engine/SpecularProfile.h"
#include "Engine/SubsurfaceProfile.h"
#include "Engine/Texture.h"
#include "Engine/TextureCollection.h"
#include "Engine/ToonProfile.h"
#include "HAL/LowLevelMemTracker.h"
#include "MaterialCache/MaterialCacheField.h"
#include "MaterialCachedData.h"
#include "MaterialDomain.h"
#include "MaterialShaderQualitySettings.h"
#include "MaterialShared.h"
#include "Materials/IMaterialBuildHost.h"
#include "Materials/IMaterialCookHost.h"
#include "Materials/IMaterialEditorOnlyDataHost.h"
#include "Materials/IMaterialHost.h"
#include "Materials/Material.h"
#include "Materials/MaterialFunctionInterface.h"
#include "Materials/MaterialFunctionInterfaceEditorFunctions.h"
#include "Materials/MaterialInstanceConstant.h"
#include "Materials/MaterialInstanceDynamic.h"
#include "Materials/MaterialInstanceLegacyCachedData.h"
#include "Materials/MaterialInstanceSupport.h"
#include "Materials/MaterialInterfaceEditorEvents.h"
#include "Materials/MaterialInterfaceExtension.h"
#include "Materials/MaterialParameterCollection.h"
#include "Materials/MaterialRenderProxyDeferredWork.h"
#include "Materials/MaterialRenderProxyDependencies.h"
#include "Materials/MaterialSharedInternal.h"
#include "Math/PerspectiveMatrix.h"
#include "MeshUVChannelInfo.h"
#include "Misc/ScopeExit.h"
#include "PipelineStateCache.h"
#include "ProfilingDebugging/CsvProfiler.h"
#include "ProfilingDebugging/LoadTimeTracker.h"
#include "PSOPrecacheEnabled.h"
#include "RenderMath.h"
#include "RenderUtils.h"
#include "RenderingAvailable.h"
#include "ShaderCodeLibrary.h"
#include "ShaderLibrary/IShaderLibraryCookHost.h"
#include "ShaderPlatformQualitySettings.h"
#include "SparseVolumeTexture/SparseVolumeTexture.h"
#include "Stats/StatsMisc.h"
#include "Stats/StatsTrace.h"
#include "UObject/EditorObjectVersion.h"
#include "UObject/FortniteMainBranchObjectVersion.h"
#include "UObject/LinkerLoad.h"
#include "UObject/ObjectSaveContext.h"
#include "UObject/Package.h"
#include "UObject/ReleaseObjectVersion.h"
#include "UObject/UE5MainStreamObjectVersion.h"
#include "UObject/UE5ReleaseStreamObjectVersion.h"
#include "UObject/UObjectIterator.h"
#include "VT/RuntimeVirtualTexture.h"

#if WITH_EDITOR
#include "Cooker/CookEvents.h"
#include "Interfaces/ITargetPlatform.h"
#include "Misc/DataValidation.h"
#include "Misc/PackageAccessTracking.h"
#include "UObject/AssetRegistryTagsContext.h"
#include "UObject/ICookInfo.h"
#endif

#include UE_INLINE_GENERATED_CPP_BY_NAME(MaterialInstance)

#if WITH_EDITORONLY_DATA
UMaterialInstanceEditorOnlyData* UMaterialInstance::GetEditorOnlyData()
{
	return UE::Materials::GetMaterialEditorOnlyDataHost().GetMaterialInstanceEditorOnlyData(*this);
}

const UMaterialInstanceEditorOnlyData* UMaterialInstance::GetEditorOnlyData() const
{
	return UE::Materials::GetMaterialEditorOnlyDataHost().GetMaterialInstanceEditorOnlyData(*this);
}
#endif // WITH_EDITORONLY_DATA

// Per-frame counters for the proxy elision, meant to be read against r.Material.MIDRenderProxyCreationMode A/B captures.
CSV_DEFINE_CATEGORY_MODULE(RENDERASSETS_API, MaterialInstance, true);

void FScalarParameterValue::GetValue(FMaterialParameterMetadata& OutResult) const
{
	OutResult.Value = ParameterValue;
#if WITH_EDITORONLY_DATA
	OutResult.ExpressionGuid = ExpressionGUID;
	OutResult.ScalarCurve = UE::MaterialInstance::ToTypedSoftObjectPtr<UCurveLinearColor>(AtlasData.Curve);
	OutResult.ScalarAtlas = UE::MaterialInstance::ToTypedSoftObjectPtr<UCurveLinearColorAtlas>(AtlasData.Atlas);
	OutResult.bUsedAsAtlasPosition = AtlasData.bIsUsedAsAtlasPosition;
#endif // WITH_EDITORONLY_DATA
}

FFontParameterValue::ValueType FFontParameterValue::GetValue(const FFontParameterValue& Parameter)
{
	ValueType Value = nullptr;
	if (Parameter.FontValue && Parameter.FontValue->Textures.IsValidIndex(Parameter.FontPage))
	{
		// get the texture for the font page
		Value = Parameter.FontValue->Textures[Parameter.FontPage];
	}
	return Value;
}

#if WITH_EDITOR
void UE::MaterialInstance::UpdateAtlasPositionScalars(TArray<FScalarParameterValue>& ScalarParameterValues)
{
	for (FScalarParameterValue& ScalarParam : ScalarParameterValues)
	{
		const FSoftObjectPath& AtlasPath = ScalarParam.AtlasData.Atlas.ToSoftObjectPath();
		const FSoftObjectPath& CurvePath = ScalarParam.AtlasData.Curve.ToSoftObjectPath();
		if (ScalarParam.AtlasData.bIsUsedAsAtlasPosition && !AtlasPath.IsNull() && !CurvePath.IsNull())
		{
			UE_COOK_DISABLE_PACKAGE_ACCESS_TRACKING_SCOPED();
			FCookLoadScope EditorOnlyLoadScope(ECookLoadType::EditorOnly);
			UCurveLinearColorAtlas* Atlas = Cast<UCurveLinearColorAtlas>(AtlasPath.TryLoad(nullptr, ELoadFlags(LOAD_NoWarn | LOAD_Quiet)));
			UCurveLinearColor* Curve = Atlas ? Cast<UCurveLinearColor>(CurvePath.TryLoad(nullptr, ELoadFlags(LOAD_NoWarn | LOAD_Quiet))) : nullptr;
			if (Curve && Atlas)
			{
				Curve->ConditionalPostLoad();
				Atlas->ConditionalPostLoad();
				int32 Index = INDEX_NONE;
				if (Atlas->GetEditorCurveIndex(Curve, Index))
				{
					ScalarParam.ParameterValue = (float)Index;
				}
			}
		}
	}
}
#endif // WITH_EDITOR

extern TAutoConsoleVariable<bool> CVarMaterialAutoEnableNaniteAssemblyUsage;

namespace UE::MaterialLOD
{
	/** Substitution happens at scene proxy creation, so any of these recreates all render state. */
	static bool GMaterialLODEnabled = false;
	static FAutoConsoleVariableRef CVarMaterialLODEnabled(
		TEXT("r.MaterialLOD.Enabled"),
		GMaterialLODEnabled,
		TEXT("When set, meshes render with their material's UMaterialInstance::LODMaterial once below\n")
		TEXT("r.MaterialLOD.ScreenSize on screen. Off by default and opted into per platform."),
		FConsoleVariableDelegate::CreateLambda([](IConsoleVariable*)
		{
			UE::Materials::GetMaterialHost().OnAllMaterialRenderStateInvalidated();
		}),
		ECVF_RenderThreadSafe);

#if !UE_BUILD_SHIPPING
	static int32 GMaterialLODDebugMode = (int32)EMaterialLODDebugMode::None;
	static FAutoConsoleVariableRef CVarMaterialLODDebugMode(
		TEXT("r.MaterialLOD.DebugMode"),
		GMaterialLODDebugMode,
		TEXT("Replaces the screen size substitution with a debug one. Ignored unless r.MaterialLOD.Enabled is set.\n")
		TEXT("Changing this recreates all render state, but does not recolour stand-ins already realised from the\n")
		TEXT("building table, so mode 3 has to be set before the level loads.\n")
		TEXT("0: off (default)\n")
		TEXT("1: render the LODs r.MaterialLOD.DebugLODIndex selects with the default (grey) material\n")
		TEXT("2: render the LODs r.MaterialLOD.DebugLODIndex selects with the material's UMaterialInstance::LODMaterial\n")
		TEXT("3: as 2, but generated building stand-ins render flat red, to show which surfaces have one"),
		FConsoleVariableDelegate::CreateLambda([](IConsoleVariable*)
		{
			UE::Materials::GetMaterialHost().OnAllMaterialRenderStateInvalidated();
		}),
		ECVF_RenderThreadSafe);

	static int32 GMaterialLODDebugLODIndex = -1;
	static FAutoConsoleVariableRef CVarMaterialLODDebugLODIndex(
		TEXT("r.MaterialLOD.DebugLODIndex"),
		GMaterialLODDebugLODIndex,
		TEXT("Which LODs r.MaterialLOD.DebugMode applies to.\n")
		TEXT("-1: the last LOD only (default)\n")
		TEXT(">=0: that LOD index and every deeper LOD"),
		FConsoleVariableDelegate::CreateLambda([](IConsoleVariable*)
		{
			UE::Materials::GetMaterialHost().OnAllMaterialRenderStateInvalidated();
		}),
		ECVF_RenderThreadSafe);
#endif

	static float GMaterialLODScreenSize = 0.023f;
	static FAutoConsoleVariableRef CVarMaterialLODScreenSize(
		TEXT("r.MaterialLOD.ScreenSize"),
		GMaterialLODScreenSize,
		TEXT("Screen size below which meshes render with their material's LODMaterial, in the same units as mesh LOD\n")
		TEXT("screen sizes (projected bounds diameter relative to the screen). 0.023 is roughly 25 pixels at 1080p."),
		FConsoleVariableDelegate::CreateLambda([](IConsoleVariable*)
		{
			UE::Materials::GetMaterialHost().OnAllMaterialRenderStateInvalidated();
		}),
		ECVF_RenderThreadSafe);

	static float GMaterialLODDistance = 0.0f;
	static FAutoConsoleVariableRef CVarMaterialLODDistance(
		TEXT("r.MaterialLOD.Distance"),
		GMaterialLODDistance,
		TEXT("When above 0, replaces r.MaterialLOD.ScreenSize: meshes swap to their LODMaterial once their bounds are this far away."),
		FConsoleVariableDelegate::CreateLambda([](IConsoleVariable*)
		{
			UE::Materials::GetMaterialHost().OnAllMaterialRenderStateInvalidated();
		}),
		ECVF_RenderThreadSafe);

	bool IsEnabled()
	{
		return GMaterialLODEnabled;
	}

#if !UE_BUILD_SHIPPING
	EMaterialLODDebugMode GetDebugMode()
	{
		if (!GMaterialLODEnabled)
		{
			return EMaterialLODDebugMode::None;
		}

		// Clamped rather than cast, so every value names an enumerator.
		return (EMaterialLODDebugMode)FMath::Clamp(GMaterialLODDebugMode,
			(int32)EMaterialLODDebugMode::None, (int32)EMaterialLODDebugMode::ForceLODMaterialDebugColor);
	}

	int32 GetDebugLODIndex()
	{
		return GMaterialLODDebugLODIndex;
	}
#endif

	float GetScreenSize()
	{
		return GMaterialLODScreenSize;
	}

	float GetDistance()
	{
		return FMath::Max(GMaterialLODDistance, 0.0f);
	}

	float GetScreenSizeForRadius(float SphereRadius)
	{
		if (GetDistance() <= 0.0f)
		{
			return GMaterialLODScreenSize;
		}

		// The reference view ALODActor and the HLOD utilities convert between screen size and distance with. Measured to
		// the nearest point of the bounding sphere, so no part of a large mesh swaps closer than the distance.
		static const FMatrix ReferenceProjection = FPerspectiveMatrix(90.0f * UE_PI / 360.0f, 1920.0f, 1080.0f, 0.01f);
		return ComputeBoundsScreenSize(FVector4::Zero(), SphereRadius, FVector4(GMaterialLODDistance + SphereRadius, 0.0f, 0.0f, 0.0f), ReferenceProjection);
	}

	UMaterialInterface* GetLODMaterial(UMaterialInterface* Material)
	{
		if (!GMaterialLODEnabled)
		{
			return nullptr;
		}

		constexpr int32 MaxParentDepth = 8;
		int32 Depth = 0;
		for (UMaterialInstance* Instance = Cast<UMaterialInstance>(Material);
			Instance != nullptr && Depth < MaxParentDepth;
			Instance = Cast<UMaterialInstance>(Instance->Parent), ++Depth)
		{
			// A stand-in never gets a stand-in of its own, at any level of the chain.
			if (Instance->bIsLODMaterial)
			{
				return nullptr;
			}
			if (Instance->LODMaterial)
			{
				return Instance->LODMaterial;
			}
		}
		return nullptr;
	}
}

DECLARE_CYCLE_STAT(TEXT("MaterialInstance CopyMatInstParams"), STAT_MaterialInstance_CopyMatInstParams, STATGROUP_Shaders);
DECLARE_CYCLE_STAT(TEXT("MaterialInstance Serialize"), STAT_MaterialInstance_Serialize, STATGROUP_Shaders);
DECLARE_CYCLE_STAT(TEXT("MaterialInstance CopyUniformParamsInternal"), STAT_MaterialInstance_CopyUniformParamsInternal, STATGROUP_Shaders);

// MaterialEditor flag that controls whether the material editor is in restrictive mode which entails:
//    - MaterialInstances that generate new shader permutations cannot have a cooked parent that is neither a base-material nor a material in the same module as the instance
//    - Force-disables the new experimental material translator
RENDERASSETS_API bool bEnableRestrictiveMaterialMode = false;

const FMaterialInstanceCachedData FMaterialInstanceCachedData::EmptyData{};

void UMaterialInstance::StartCacheUniformExpressions() const
{
	bCachingUniformExpressions = true;
#if WITH_ODSC
	UE::Materials::GetMaterialHost().RegisterODSCMaterialInstance(this);
#endif
}

void UMaterialInstance::FinishCacheUniformExpressions() const
{
	bCachingUniformExpressions = false;
}

void FMaterialInstanceRenderProxy::StartCacheUniformExpressions() const
{
	Owner->StartCacheUniformExpressions();
}

void FMaterialInstanceRenderProxy::FinishCacheUniformExpressions() const
{
	Owner->FinishCacheUniformExpressions();
}

/**
 * Cache uniform expressions for the given material.
 * @param MaterialInstance - The material instance for which to cache uniform expressions.
 */
void CacheMaterialInstanceUniformExpressions(const UMaterialInstance* MaterialInstance, bool bRecreateUniformBuffer)
{
	if (FMaterialInstanceRenderProxy* InstanceRenderProxy = MaterialInstance->GetInstanceRenderProxy())
	{
		InstanceRenderProxy->CacheUniformExpressions_GameThread(bRecreateUniformBuffer);
	}
}

#if WITH_EDITOR
/**
 * Recaches uniform expressions for all material instances with a given parent.
 * WARNING: This function is a noop outside of the Editor!
 * @param ParentMaterial - The parent material to look for.
 */
void RecacheMaterialInstanceUniformExpressions(const UMaterialInterface* ParentMaterial, bool bRecreateUniformBuffer)
{
	if (GIsEditor && FApp::CanEverRender())
	{
		UE_LOGF(LogMaterial,Verbose,"Recaching MI Uniform Expressions for parent %ls", *ParentMaterial->GetFullName());
		TArray<FMICReentranceGuard> ReentranceGuards;
		for (TObjectIterator<UMaterialInstance> It(/*AdditionalExclusionFlags = */RF_ClassDefaultObject, /*InInternalExclusionFlags = */EInternalObjectFlags::Garbage); It; ++It)
		{
			UMaterialInstance* MaterialInstance = *It;
			do 
			{
				if (MaterialInstance->Parent == ParentMaterial)
				{
					UE_LOGF(LogMaterial,Verbose,"--> %ls", *MaterialInstance->GetFullName());
					CacheMaterialInstanceUniformExpressions(*It, bRecreateUniformBuffer);
					break;
				}
				new (ReentranceGuards) FMICReentranceGuard(MaterialInstance);
				MaterialInstance = Cast<UMaterialInstance>(MaterialInstance->Parent);
			} while (MaterialInstance && !MaterialInstance->GetReentrantFlag());
			ReentranceGuards.Reset();
		}
	}
}
#endif // #if WITH_EDITOR

FMaterialInstanceRenderProxy::FMaterialInstanceRenderProxy(UMaterialInstance* InOwner)
	: FMaterialRenderProxy(InOwner->GetName())
	, Parent(NULL)
	, Owner(InOwner)
	, GameThreadParent(NULL)
{
}

void FMaterialInstanceRenderProxy::GameThread_Destroy()
{
	FMaterialInstanceRenderProxy* RenderProxy = this;
	ENQUEUE_RENDER_COMMAND(FDestroyMaterialInstanceResourceCommand)(
		[RenderProxy](FRHICommandList& RHICmdList)
		{
			delete RenderProxy;
		});
}

const FMaterialRenderProxy* FMaterialInstanceRenderProxy::GetParentRenderProxy() const
{
	// Garbage collection runs BeginDestroy incrementally, so a parent can release its proxy before this child's own BeginDestroy command drops our
	// uniform buffer. Resolving past the parent would switch to another static permutation, whose layout no longer matches that buffer.
	if (const UMaterialInstance* ParentInstance = Cast<const UMaterialInstance>(Parent))
	{
		return ParentInstance->ResolveRenderProxy(/*bIncludeReleasedRenderThreadProxies*/ true);
	}
	return Parent->GetRenderProxy();
}

#if 0
const FMaterial& FMaterialInstanceResource::GetMaterialWithFallback(ERHIFeatureLevel::Type InFeatureLevel, const FMaterialRenderProxy*& OutFallbackMaterialRenderProxy) const
{
	checkSlow(IsInParallelRenderingThread());

	if (Parent)
	{
		if (Owner->bHasStaticPermutationResource)
		{
			const EMaterialQualityLevel::Type ActiveQualityLevel = GetCachedMaterialQualityLevel();
			FMaterialResource* StaticPermutationResource = FindMaterialResource(Owner->StaticPermutationMaterialResources, GetFeatureLevelShaderPlatform_Checked(InFeatureLevel), ActiveQualityLevel, true);
			if (StaticPermutationResource)
			{
				if (StaticPermutationResource->IsRenderingThreadShaderMapComplete())
				{
					// Verify that compilation has been finalized, the rendering thread shouldn't be touching it otherwise
					checkSlow(StaticPermutationResource->GetRenderingThreadShaderMap()->IsCompilationFinalized());
					// The shader map reference should have been NULL'ed if it did not compile successfully
					checkSlow(StaticPermutationResource->GetRenderingThreadShaderMap()->CompiledSuccessfully());
					return *StaticPermutationResource;
				}
				else
				{
					EMaterialDomain Domain = (EMaterialDomain)StaticPermutationResource->GetMaterialDomain();
					UMaterial* FallbackMaterial = UMaterial::GetDefaultMaterial(Domain);
					//there was an error, use the default material's resource
					OutFallbackMaterialRenderProxy = FallbackMaterial->GetRenderProxy();
					return OutFallbackMaterialRenderProxy->GetMaterialWithFallback(InFeatureLevel, OutFallbackMaterialRenderProxy);
				}
			}
		}
		else
		{
			//use the parent's material resource
			return Parent->GetRenderProxy()->GetMaterialWithFallback(InFeatureLevel, OutFallbackMaterialRenderProxy);
		}
	}

	// No Parent, or no StaticPermutationResource. This seems to happen if the parent is in the process of using the default material since it's being recompiled or failed to do so.
	UMaterial* FallbackMaterial = UMaterial::GetDefaultMaterial(MD_Surface);
	OutFallbackMaterialRenderProxy = FallbackMaterial->GetRenderProxy();
	return OutFallbackMaterialRenderProxy->GetMaterialWithFallback(InFeatureLevel, OutFallbackMaterialRenderProxy);
}
#endif // 0

const FMaterialRenderProxy* FMaterialInstanceRenderProxy::GetFallback(ERHIFeatureLevel::Type InFeatureLevel) const
{
	if (Parent)
	{
		if (Owner->bHasStaticPermutationResource)
		{
			EMaterialQualityLevel::Type ActiveQualityLevel = GetCachedMaterialQualityLevel();
			FMaterialResource* StaticPermutationResource = FindMaterialResource(Owner->StaticPermutationMaterialResources, GetFeatureLevelShaderPlatform_Checked(InFeatureLevel), ActiveQualityLevel, true);
			if (StaticPermutationResource)
			{
				EMaterialDomain Domain = (EMaterialDomain)StaticPermutationResource->GetMaterialDomain();
				UMaterial* FallbackMaterial = UMaterial::GetDefaultMaterial(Domain);
				//there was an error, use the default material's resource
				return FallbackMaterial->GetRenderProxy();
			}
		}
		else
		{
			//use the parent's material resource
			return GetParentRenderProxy()->GetFallback(InFeatureLevel);
		}
	}

	// No Parent, or no StaticPermutationResource. This seems to happen if the parent is in the process of using the default material since it's being recompiled or failed to do so.
	UMaterial* FallbackMaterial = UMaterial::GetDefaultMaterial(MD_Surface);
	return FallbackMaterial->GetRenderProxy();
}

const FMaterial* FMaterialInstanceRenderProxy::GetMaterialNoFallback(ERHIFeatureLevel::Type InFeatureLevel) const
{
	checkSlow(IsInParallelRenderingThread());

	if (Parent)
	{
		if (Owner->bHasStaticPermutationResource)
		{
			EMaterialQualityLevel::Type ActiveQualityLevel = GetCachedMaterialQualityLevel();
			const FMaterialResource* StaticPermutationResource = FindMaterialResource(Owner->StaticPermutationMaterialResources, GetFeatureLevelShaderPlatform_Checked(InFeatureLevel), ActiveQualityLevel, true);
			if (StaticPermutationResource && StaticPermutationResource->GetRenderingThreadShaderMap())
			{
				return StaticPermutationResource;
			}
		}
		else
		{
			const FMaterialRenderProxy* ParentProxy = GetParentRenderProxy();
			if (ParentProxy)
			{
				return ParentProxy->GetMaterialNoFallback(InFeatureLevel);
			}
		}
	}
	return nullptr;
}

bool FMaterialInstanceRenderProxy::IsAwaitingRenderingThreadShaderMap(ERHIFeatureLevel::Type InFeatureLevel) const
{
	checkSlow(IsInParallelRenderingThread());

	if (Parent)
	{
		if (Owner->bHasStaticPermutationResource)
		{
			EMaterialQualityLevel::Type ActiveQualityLevel = GetCachedMaterialQualityLevel();
			const FMaterialResource* StaticPermutationResource = FindMaterialResource(Owner->StaticPermutationMaterialResources, GetFeatureLevelShaderPlatform_Checked(InFeatureLevel), ActiveQualityLevel, true);
			return StaticPermutationResource && !StaticPermutationResource->IsRenderingThreadShaderMapAssigned();
		}

		const FMaterialRenderProxy* ParentProxy = GetParentRenderProxy();
		return ParentProxy && ParentProxy->IsAwaitingRenderingThreadShaderMap(InFeatureLevel);
	}
	return false;
}

UMaterialInterface* FMaterialInstanceRenderProxy::GetMaterialInterface() const
{
	return Owner;
}

bool FMaterialInstanceRenderProxy::GetParameterValue(EMaterialParameterType Type, const FHashedMaterialParameterInfo& ParameterInfo, FMaterialParameterValue& OutValue, const FMaterialRenderContext& Context) const
{
	checkSlow(IsInParallelRenderingThread());

	bool bResult = false;

	// Check for hard-coded parameters
	if (Type == EMaterialParameterType::Scalar)
	{
		float ProfileId = 0.0f;
		bResult = GetProfileIdByParameterName(ParameterInfo, ProfileId);
		if (bResult)
		{
			OutValue = ProfileId;
		}
	}

	if (!bResult)
	{
		// Check for instances overrides
		switch (Type)
		{
			case EMaterialParameterType::StaticSwitch: bResult = RenderThread_GetParameterValue<bool>(ParameterInfo, OutValue); break;
			case EMaterialParameterType::Scalar: bResult = RenderThread_GetParameterValue<float>(ParameterInfo, OutValue); break;
			case EMaterialParameterType::Vector: bResult = RenderThread_GetParameterValue<FLinearColor>(ParameterInfo, OutValue); break;
			case EMaterialParameterType::DoubleVector: bResult = RenderThread_GetParameterValue<FVector4d>(ParameterInfo, OutValue); break;
			case EMaterialParameterType::Texture: bResult = RenderThread_GetParameterValue<const UTexture*>(ParameterInfo, OutValue); break;
			case EMaterialParameterType::TextureCollection: bResult = RenderThread_GetParameterValue<const UTextureCollection*>(ParameterInfo, OutValue); break;
			case EMaterialParameterType::RuntimeVirtualTexture: bResult = RenderThread_GetParameterValue<const URuntimeVirtualTexture*>(ParameterInfo, OutValue); break;
			case EMaterialParameterType::SparseVolumeTexture: bResult = RenderThread_GetParameterValue<const USparseVolumeTexture*>(ParameterInfo, OutValue); break;
			case EMaterialParameterType::ParameterCollection: bResult = RenderThread_GetParameterValue<const UMaterialParameterCollection*>(ParameterInfo, OutValue); break;
			case EMaterialParameterType::MaterialCacheField: bResult = RenderThread_GetParameterValue<const UMaterialCacheField*>(ParameterInfo, OutValue); break;
			case EMaterialParameterType::ToonProfile:
			{
				const int32 Index = RenderThread_FindParameterByNameInternal<UE::Materials::FMaterialProfileRef>(ParameterInfo);
				if (Index != INDEX_NONE && IsValidParameterValue(ToonProfileParameterArray.Array[Index].Value))
				{
					// We have found an override for this ParameterInfo, so we get the ID from the profile overriding the base one.
					OutValue = ToonProfileParameterArray.Array[Index].Value.GetProfileId();
					bResult = true;
				}
				// If bResult is false, we will recurse/check the parent material, or material instance, for an override using the GetParameterValue below.
				break;
			}
			default: ensure(false); break; // other parameter types are not expected on the render thread
		}
	}

	if (!bResult && Parent)
	{
		// Check parent
		FHashedMaterialParameterInfo ParentParameterInfo;
		if (ParameterInfo.RemapLayerIndex(ParentLayerIndexRemap, ParentParameterInfo))
		{
			bResult = GetParentRenderProxy()->GetParameterValue(Type, ParentParameterInfo, OutValue, Context);
		}
	}

	return bResult;
}

bool FMaterialInstanceRenderProxy::GetUserSceneTextureOverride(FName& InOutName) const
{
	checkSlow(IsInParallelRenderingThread());

	// Number of overrides possible is small (maximum 6, in most practical cases 1 or 2), and FName comparison cheap,
	// so the assumption is that an array search will be cheaper than the overhead of going through a hash lookup.
	// Plus an array takes half the space of THashedMaterialParameterMap, saving memory.
	for (const FUserSceneTextureOverride& Override : UserSceneTextureOverrides)
	{
		if (Override.Key == InOutName && Override.Value != NAME_None)
		{
			InOutName = Override.Value;
			return true;
		}
	}

	if (Parent)
	{
		return GetParentRenderProxy()->GetUserSceneTextureOverride(InOutName);
	}
	else
	{
		return false;
	}
}

EBlendableLocation FMaterialInstanceRenderProxy::GetBlendableLocation(const FMaterial* Base) const
{
	check(Base);
	checkSlow(IsInParallelRenderingThread());

	// Can't be overridden to BL_ReplacingTonemapper
	if (PostProcessBlendableOverrides.bOverrideBlendableLocation && PostProcessBlendableOverrides.BlendableLocationOverride != BL_ReplacingTonemapper)
	{
		// Can't be overridden from BL_ReplacingTonemapper 
		if ((EBlendableLocation)Base->GetBlendableLocation() == BL_ReplacingTonemapper)
		{
			return BL_ReplacingTonemapper;
		}

		return PostProcessBlendableOverrides.BlendableLocationOverride;
	}
	else if (Parent)
	{
		return GetParentRenderProxy()->GetBlendableLocation(Base);
	}
	else
	{
		return (EBlendableLocation)Base->GetBlendableLocation();
	}
}

int32 FMaterialInstanceRenderProxy::GetBlendablePriority(const FMaterial* Base) const
{
	check(Base);
	checkSlow(IsInParallelRenderingThread());

	if (PostProcessBlendableOverrides.bOverrideBlendablePriority)
	{
		return PostProcessBlendableOverrides.BlendablePriorityOverride;
	}
	else if (Parent)
	{
		return GetParentRenderProxy()->GetBlendablePriority(Base);
	}
	else
	{
		return Base->GetBlendablePriority();
	}
}


void UMaterialInstance::PropagateDataToMaterialProxy()
{
	if (FMaterialInstanceRenderProxy* LocalRenderProxy = GetInstanceRenderProxy())
	{
		GetPartial<FMaterialInterfaceExtension>().PropagateInstanceToonProfiles();
		UpdateMaterialRenderProxy(*LocalRenderProxy);
	}
}

void FMaterialInstanceRenderProxy::GameThread_SetParent(UMaterialInterface* ParentMaterialInterface)
{
	// @todo loadtimes: this is no longer valid because of the ParallelFor calling AddPrimitive in UnrealEngine.cpp
	// check(IsInGameThread() || IsAsyncLoading());

	if (GameThreadParent != ParentMaterialInterface)
	{
		// Set the game thread accessible parent.
		UMaterialInterface* OldParent = GameThreadParent;
		GameThreadParent = ParentMaterialInterface;

		// Set the rendering thread's parent and instance pointers.
		check(ParentMaterialInterface != NULL);
		FMaterialInstanceRenderProxy* RenderProxy = this;
		ENQUEUE_RENDER_COMMAND(InitMaterialInstanceResource)(
			[RenderProxy, ParentMaterialInterface](FRHICommandListImmediate& RHICmdList)
			{
				RenderProxy->Parent = ParentMaterialInterface;
				RenderProxy->InvalidateUniformExpressionCache(true);
			});

		if (OldParent)
		{
			// make sure that the old parent sticks around until we've set the new parent on FMaterialInstanceResource
			OldParent->ParentRefFence.BeginFence();
		}
	}
}

void FMaterialInstanceRenderProxy::GameThread_UpdateCachedData(const FMaterialInstanceCachedData& CachedData)
{
	ENQUEUE_RENDER_COMMAND(MaterialInstanceResource_UpdateCachedData)(
		[RenderProxy = this, ParentLayerIndexRemap = CachedData.ParentLayerIndexRemap](FRHICommandListImmediate& RHICmdList) mutable
		{
			RenderProxy->ParentLayerIndexRemap = MoveTemp(ParentLayerIndexRemap);
		});
}

// Matches GetTypeHash for FMemoryImageMaterialParameterInfo
static uint32 GetTypeHashLegacy(const FHashedMaterialParameterInfoPacked& Value)
{
	return HashCombine(HashCombine(GetTypeHash(Value.Name), (int32)Value.Index), (uint32)Value.Association);
}

template <typename TInstanceType>
static bool SortMaterialInstanceParametersPredicate(
	const typename THashedMaterialParameterMap<TInstanceType>::TNamedParameter& Left,
	const typename THashedMaterialParameterMap<TInstanceType>::TNamedParameter& Right)
{
	// To keep the array sort the same as it has been historically, sort by the legacy type hash, not THashedMaterialParameterMap::TypeHash.
	// This only matters for duplicate items, where earlier duplicates take precedence over later ones.  Duplicates are exceedingly rare, and
	// possibly due to bugs, but we want to err on the side of preserving existing behavior.
	return GetTypeHashLegacy(Left.Info) < GetTypeHashLegacy(Right.Info);
}

void FMaterialInstanceRenderProxy::InitMIParameters(FMaterialInstanceParameterSet& ParameterSet)
{
	InvalidateUniformExpressionCache(false);

	// Sort the parameters.  Originally this was done so a binary lookup could be used.  We now have a hash table, but we're trying to preserve
	// the sort order logic to maintain consistent behavior where duplicate items occur.
	ParameterSet.ScalarParameters.Sort(SortMaterialInstanceParametersPredicate<float>);
	ParameterSet.VectorParameters.Sort(SortMaterialInstanceParametersPredicate<FLinearColor>);
	ParameterSet.DoubleVectorParameters.Sort(SortMaterialInstanceParametersPredicate<FVector4d>);
	ParameterSet.TextureParameters.Sort(SortMaterialInstanceParametersPredicate<const UTexture*>);
	ParameterSet.TextureCollectionParameters.Sort(SortMaterialInstanceParametersPredicate<const UTextureCollection*>);
	ParameterSet.RuntimeVirtualTextureParameters.Sort(SortMaterialInstanceParametersPredicate<const URuntimeVirtualTexture*>);
	ParameterSet.SparseVolumeTextureParameters.Sort(SortMaterialInstanceParametersPredicate<const USparseVolumeTexture*>);
	ParameterSet.ParameterCollectionParameters.Sort(SortMaterialInstanceParametersPredicate<const UMaterialParameterCollection*>);
	ParameterSet.ToonProfileParameters.Sort(SortMaterialInstanceParametersPredicate<UE::Materials::FMaterialProfileRef>);
	ParameterSet.MaterialCacheFieldParameters.Sort(SortMaterialInstanceParametersPredicate<const UMaterialCacheField*>);

	StaticSwitchParameterArray.Array = MoveTemp(ParameterSet.StaticSwitchParameters);
	ScalarParameterArray.Array = MoveTemp(ParameterSet.ScalarParameters);
	VectorParameterArray.Array = MoveTemp(ParameterSet.VectorParameters);
	DoubleVectorParameterArray.Array = MoveTemp(ParameterSet.DoubleVectorParameters);
	TextureParameterArray.Array = MoveTemp(ParameterSet.TextureParameters);
	TextureCollectionParameterArray.Array = MoveTemp(ParameterSet.TextureCollectionParameters);
	RuntimeVirtualTextureParameterArray.Array = MoveTemp(ParameterSet.RuntimeVirtualTextureParameters);
	SparseVolumeTextureParameterArray.Array = MoveTemp(ParameterSet.SparseVolumeTextureParameters);
	ParameterCollectionParameterArray.Array = MoveTemp(ParameterSet.ParameterCollectionParameters);
	ToonProfileParameterArray.Array = MoveTemp(ParameterSet.ToonProfileParameters);
	MaterialCacheFieldParameterArray.Array = MoveTemp(ParameterSet.MaterialCacheFieldParameters);
	UserSceneTextureOverrides = MoveTemp(ParameterSet.UserSceneTextureOverrides);
	PostProcessBlendableOverrides = ParameterSet.PostProcessBlendableOverrides;

	// Build hash tables.
	StaticSwitchParameterArray.HashAddAllItems();
	ScalarParameterArray.HashAddAllItems();
	VectorParameterArray.HashAddAllItems();
	DoubleVectorParameterArray.HashAddAllItems();
	TextureParameterArray.HashAddAllItems();
	TextureCollectionParameterArray.HashAddAllItems();
	RuntimeVirtualTextureParameterArray.HashAddAllItems();
	SparseVolumeTextureParameterArray.HashAddAllItems();
	ParameterCollectionParameterArray.HashAddAllItems();
	ToonProfileParameterArray.HashAddAllItems();
	MaterialCacheFieldParameterArray.HashAddAllItems();
}

void FMaterialInstanceRenderProxy::EvaluateParameterCollections(FRHICommandListBase& RHICmdList, FUniformExpressionCache& OutUniformExpressionCache, const FMaterialRenderContext& Context, FUniformExpressionCacheAsyncUpdater* Updater) const
{
	FMaterialRenderProxy::EvaluateParameterCollections(RHICmdList, OutUniformExpressionCache, Context, Updater);

	for (FGuid& CollectionStateId : OutUniformExpressionCache.ParameterCollections)
	{
		for (auto&& Entry : ParameterCollectionParameterArray.Array)
		{
			if (Entry.Value && Entry.Value->IsInstanceOf(CollectionStateId))
			{
				CollectionStateId = Entry.Value->StateId;
				break;
			}
		}
	}
}


// Cheap pre-check before the full AreParameterOverridesValueRedundant() scan: the parameter just set is the one most likely to differ.
static bool IsSingleOverrideRedundant(const UMaterialInterface* Parent, const FScalarParameterValue& Param)
{
	if (!Parent || Param.ParameterInfo.Association != EMaterialParameterAssociation::GlobalParameter)
	{
		return false;
	}
	float ParentValue = 0.0f;
	return Parent->GetScalarParameterValue(Param.ParameterInfo, ParentValue) && ParentValue == Param.ParameterValue;
}

static bool IsSingleOverrideRedundant(const UMaterialInterface* Parent, const FVectorParameterValue& Param)
{
	if (!Parent || Param.ParameterInfo.Association != EMaterialParameterAssociation::GlobalParameter)
	{
		return false;
	}
	FLinearColor ParentValue(ForceInit);
	return Parent->GetVectorParameterValue(Param.ParameterInfo, ParentValue) && ParentValue == Param.ParameterValue;
}

static bool IsSingleOverrideRedundant(const UMaterialInterface* Parent, const FTextureParameterValue& Param)
{
	if (!Parent || Param.ParameterInfo.Association != EMaterialParameterAssociation::GlobalParameter)
	{
		return false;
	}
	UTexture* ParentValue = nullptr;
	return Parent->GetTextureParameterValue(Param.ParameterInfo, ParentValue) && ParentValue == Param.ParameterValue;
}

static bool IsFontOverrideValueRedundant(const UMaterialInterface& Parent, const FFontParameterValue& Param)
{
	FMaterialParameterMetadata ParentValue;
	return Parent.GetParameterValue(EMaterialParameterType::Font, FHashedMaterialParameterInfo(Param.ParameterInfo), ParentValue, EMaterialGetParameterValueFlags::CheckAll)
		&& ParentValue.Value.Font.Value == Param.FontValue
		&& ParentValue.Value.Font.Page == Param.FontPage;
}

static bool IsSingleOverrideRedundant(const UMaterialInterface* Parent, const FFontParameterValue& Param)
{
	if (!Parent || Param.ParameterInfo.Association != EMaterialParameterAssociation::GlobalParameter)
	{
		return false;
	}
	return IsFontOverrideValueRedundant(*Parent, Param);
}

template <typename ParameterType>
static bool IsSingleOverrideRedundant(const UMaterialInterface* /*Parent*/, const ParameterType& /*Param*/)
{
	// Types the redundancy scan doesn't compare are treated as non-redundant, so setting one creates the proxy.
	return false;
}

bool UMaterialInstance::IsEligibleForRenderProxyElision() const
{
	// Elide only with an immutable parent (!GIsEditor, never a MID) and on the game thread (parent expression data lookup).
	// Processes that never render create no proxy, so skip the parent lookup: it can sync load the parent's default textures.
	return FApp::CanEverRender()
		&& UE::MaterialInstance::GetMIDRenderProxyCreationMode() == UE::MaterialInstance::EMIDRenderProxyCreationMode::ElideWhileRedundant
		&& !GIsEditor && IsInGameThread() && Parent && !Parent->IsA<UMaterialInstanceDynamic>()
		&& !GetInstanceRenderProxy();
}

FMaterialInstanceRenderProxy* UMaterialInstance::PrepareRenderProxyForParameterUpdate(bool bSingleOverrideRedundant)
{
	if (!FApp::CanEverRender())
	{
		return nullptr;
	}

	const UMaterial* Material = GetMaterial_Concurrent();
	if (Material != nullptr)
	{
		EMaterialDomain Domain = Material->MaterialDomain;
		// check if this material has any relevance to path tracing
		if (Domain != MD_PostProcess && Domain != MD_UI && !GetUsageByFlag(MATUSAGE_EditorCompositing))
		{
			UE::Materials::GetMaterialHost().InvalidatePathTracedOutputForMaterialParameter();
		}
	}

	FMaterialInstanceRenderProxy* LocalRenderProxy = GetInstanceRenderProxy();
	if (!LocalRenderProxy)
	{
		if (!Parent)
		{
			// No parent: keep using the default material proxy.
			return nullptr;
		}

		if (bSingleOverrideRedundant && IsEligibleForRenderProxyElision() && AreRemainingOverridesValueRedundant())
		{
			CSV_CUSTOM_STAT(MaterialInstance, ElidedParameterSets, 1, ECsvCustomStatOp::Accumulate);
			// No proxy created: callers must not assume GetInstanceRenderProxy() is valid after a parameter set.
			return nullptr;
		}

		const bool bPublished = InitializeRenderProxy(UMaterialInstance::ERenderProxyInitMode::Immediate);
		if (HasAnyFlags(RF_BeginDestroyed))
		{
			// A push landing after the BeginDestroy release command would recache uniform expressions on a proxy already marked for collection, which FMaterialRenderProxy::CacheUniformExpressions treats as fatal.
			return nullptr;
		}
		if (bPublished && IsInGameThread())
		{
			// Immediate mode ran InitResources here, which pushed the full parameter set including this one.
			return nullptr;
		}
		// Off the game thread the frame-start drain pushes the full set, and a lost publication race means another creator is wiring the proxy; push this value now either way so it is not a frame late.
		LocalRenderProxy = GetInstanceRenderProxy();
	}

	return LocalRenderProxy;
}

/**
* Updates a parameter on the material instance from the game thread.
*/
template <typename ParameterType>
void GameThread_UpdateMIParameter(UMaterialInstance* Instance, const ParameterType& Parameter)
{
	const bool bSingleOverrideRedundant =
		Instance->IsEligibleForRenderProxyElision()
		&& IsSingleOverrideRedundant(Instance->Parent, Parameter);

	if (FMaterialInstanceRenderProxy* RenderProxy = Instance->PrepareRenderProxyForParameterUpdate(bSingleOverrideRedundant))
	{
		const FMaterialParameterInfo& ParameterInfo = Parameter.ParameterInfo;
		typename ParameterType::ValueType Value = ParameterType::GetValue(Parameter);
		ENQUEUE_RENDER_COMMAND(SetMIParameterValue)(
			[RenderProxy, ParameterInfo, Value](FRHICommandListImmediate& RHICmdList)
			{
				RenderProxy->RenderThread_UpdateParameter(ParameterInfo, Value);
				RenderProxy->CacheUniformExpressions(RHICmdList, false);
			});
	}
}


bool UMaterialInstance::AreParameterOverridesValueRedundant() const
{
	// Conservative by design: uncompared parameter types and non-global (layer/blend) associations return false, and comparisons use exact equality on purpose.
	if (!Parent)
	{
		return false;
	}

	// Uncompared parameter types always veto; keep this list in sync with the array checks in HasAnyParameterOverride().
	if (DoubleVectorParameterValues.Num() > 0
		|| UserSceneTextureOverrides.Num() > 0)
	{
		return false;
	}

	bool bHasAnyOverride = false;

	for (const FScalarParameterValue& Param : ScalarParameterValues)
	{
		if (Param.ParameterInfo.Association != EMaterialParameterAssociation::GlobalParameter)
		{
			return false;
		}
		bHasAnyOverride = true;
		float ParentValue = 0.0f;
		if (!Parent->GetScalarParameterValue(Param.ParameterInfo, ParentValue) || ParentValue != Param.ParameterValue)
		{
			return false;
		}
	}

	for (const FVectorParameterValue& Param : VectorParameterValues)
	{
		if (Param.ParameterInfo.Association != EMaterialParameterAssociation::GlobalParameter)
		{
			return false;
		}
		bHasAnyOverride = true;
		FLinearColor ParentValue(ForceInit);
		if (!Parent->GetVectorParameterValue(Param.ParameterInfo, ParentValue) || ParentValue != Param.ParameterValue)
		{
			return false;
		}
	}

	for (const FTextureParameterValue& Param : TextureParameterValues)
	{
		if (Param.ParameterInfo.Association != EMaterialParameterAssociation::GlobalParameter)
		{
			return false;
		}
		bHasAnyOverride = true;
		UTexture* ParentValue = nullptr;
		if (!Parent->GetTextureParameterValue(Param.ParameterInfo, ParentValue) || ParentValue != Param.ParameterValue)
		{
			return false;
		}
	}

	if (TextureCollectionParameterValues.Num() > 0
		|| ParameterCollectionParameterValues.Num() > 0
		|| RuntimeVirtualTextureParameterValues.Num() > 0
		|| SparseVolumeTextureParameterValues.Num() > 0
		|| ToonProfileParameterValues.Num() > 0
		|| MaterialCacheFieldParameterValues.Num() > 0)
	{
		return false;
	}

	for (const FFontParameterValue& Param : FontParameterValues)
	{
		if (Param.ParameterInfo.Association != EMaterialParameterAssociation::GlobalParameter)
		{
			return false;
		}
		bHasAnyOverride = true;
		if (!IsFontOverrideValueRedundant(*Parent, Param))
		{
			return false;
		}
	}

	// An instance with no comparable overrides at all is not "redundant" here.
	return bHasAnyOverride;
}
bool UMaterialInstance::AreRemainingOverridesValueRedundant()
{
	// Render-relevant non-parameter overrides (blendable location/priority, profiles, base properties, Nanite) are publicly mutable without a setter, so they are re-verified on every set.
	if (!AreRenderRelevantNonParameterOverridesRedundant())
	{
		return false;
	}

	// The parameter arrays only change through setters (each verified on its own set) or through materializing bulk copies, so their scan runs once per arming.
	if (!bPendingFullRedundancyCheck)
	{
		return true;
	}

	TRACE_CPUPROFILER_EVENT_SCOPE(MaterialInstance_ElideRedundantProxyCheck);
	const bool bRedundant = AreParameterOverridesValueRedundant();
	if (bRedundant)
	{
		// Nothing re-arms the flag on failure, so a failed scan stays pending: materialization is expected to follow but is not guaranteed by this call.
		bPendingFullRedundancyCheck = false;
	}
	return bRedundant;
}

#if WITH_EDITOR
template<typename ParameterType>
static void RemapLayerParameterIndicesArray(TArray<ParameterType>& Parameters, const TArray<int32>& RemapLayerIndices)
{
	int32 ParameterIndex = 0;
	while (ParameterIndex < Parameters.Num())
	{
		ParameterType& Parameter = Parameters[ParameterIndex];
		bool bRemovedParameter = false;
		if (Parameter.ParameterInfo.Association == LayerParameter)
		{
			const int32 NewIndex = RemapLayerIndices.IsValidIndex(Parameter.ParameterInfo.Index) ? RemapLayerIndices[Parameter.ParameterInfo.Index] : INDEX_NONE;
			if (NewIndex != INDEX_NONE)
			{
				Parameter.ParameterInfo.Index = NewIndex;
			}
			else
			{
				bRemovedParameter = true;
			}
		}
		else if (Parameter.ParameterInfo.Association == BlendParameter)
		{
			const int32 NewIndex = RemapLayerIndices.IsValidIndex(Parameter.ParameterInfo.Index + 1) ? RemapLayerIndices[Parameter.ParameterInfo.Index + 1] : INDEX_NONE;
			if (NewIndex != INDEX_NONE)
			{
				Parameter.ParameterInfo.Index = NewIndex - 1;
			}
			else
			{
				bRemovedParameter = true;
			}
		}
		if (bRemovedParameter)
		{
			Parameters.RemoveAt(ParameterIndex);
		}
		else
		{
			++ParameterIndex;
		}
	}
}

template<typename ParameterType>
static void SwapLayerParameterIndicesArray(TArray<ParameterType>& Parameters, int32 OriginalIndex, int32 NewIndex)
{
	check(OriginalIndex > 0);
	check(NewIndex > 0);

	for (ParameterType& Parameter : Parameters)
	{
		if (Parameter.ParameterInfo.Association == LayerParameter)
		{
			if(Parameter.ParameterInfo.Index == OriginalIndex) Parameter.ParameterInfo.Index = NewIndex;
			else if (Parameter.ParameterInfo.Index == NewIndex) Parameter.ParameterInfo.Index = OriginalIndex;
		}
		else if (Parameter.ParameterInfo.Association == BlendParameter)
		{
			if (Parameter.ParameterInfo.Index == OriginalIndex - 1) Parameter.ParameterInfo.Index = NewIndex - 1;
			else if (Parameter.ParameterInfo.Index == NewIndex - 1) Parameter.ParameterInfo.Index = OriginalIndex - 1;
		}
	}
}

template<typename ParameterType>
static void RemoveLayerParameterIndicesArray(TArray<ParameterType>& Parameters, int32 RemoveIndex)
{
	int32 ParameterIndex = 0;
	while (ParameterIndex < Parameters.Num())
	{
		ParameterType& Parameter = Parameters[ParameterIndex];
		bool bRemovedParameter = false;
		if (Parameter.ParameterInfo.Association == LayerParameter)
		{
			const int32 Index = Parameter.ParameterInfo.Index;
			if (Index == RemoveIndex)
			{
				bRemovedParameter = true;
			}
			else if (Index > RemoveIndex)
			{
				Parameter.ParameterInfo.Index--;
			}
		}
		else if (Parameter.ParameterInfo.Association == BlendParameter)
		{
			const int32 Index = Parameter.ParameterInfo.Index + 1;
			if (Index == RemoveIndex)
			{
				bRemovedParameter = true;
			}
			else if (Index > RemoveIndex)
			{
				Parameter.ParameterInfo.Index--;
			}
		}
		if (bRemovedParameter)
		{
			Parameters.RemoveAt(ParameterIndex);
		}
		else
		{
			++ParameterIndex;
		}
	}
}


void UMaterialInstance::SwapLayerParameterIndices(int32 OriginalIndex, int32 NewIndex)
{
	if (OriginalIndex != NewIndex)
	{
		// The pending caches of this instance and of the instances derived from it read the parameters written below.
		UE::Materials::GetMaterialBuildHost().AsyncCache_CancelForEdit(*this);

		FStaticParameterSetEditorOnlyData* EditorOnlyStaticParameters = UE::Materials::GetMaterialEditorOnlyDataHost().GetMaterialInstanceStaticParameters(*this);
		SwapLayerParameterIndicesArray(ScalarParameterValues, OriginalIndex, NewIndex);
		SwapLayerParameterIndicesArray(VectorParameterValues, OriginalIndex, NewIndex);
		SwapLayerParameterIndicesArray(DoubleVectorParameterValues, OriginalIndex, NewIndex);
		SwapLayerParameterIndicesArray(TextureParameterValues, OriginalIndex, NewIndex);
		SwapLayerParameterIndicesArray(TextureCollectionParameterValues, OriginalIndex, NewIndex);
		SwapLayerParameterIndicesArray(ParameterCollectionParameterValues, OriginalIndex, NewIndex);
		SwapLayerParameterIndicesArray(RuntimeVirtualTextureParameterValues, OriginalIndex, NewIndex);
		SwapLayerParameterIndicesArray(SparseVolumeTextureParameterValues, OriginalIndex, NewIndex);
		SwapLayerParameterIndicesArray(ToonProfileParameterValues, OriginalIndex, NewIndex);
		SwapLayerParameterIndicesArray(MaterialCacheFieldParameterValues, OriginalIndex, NewIndex);
		SwapLayerParameterIndicesArray(FontParameterValues, OriginalIndex, NewIndex);
		SwapLayerParameterIndicesArray(StaticParametersRuntime.StaticSwitchParameters, OriginalIndex, NewIndex);
		if (EditorOnlyStaticParameters)
		{
			SwapLayerParameterIndicesArray(EditorOnlyStaticParameters->StaticComponentMaskParameters, OriginalIndex, NewIndex);
		}
	}
}

void UMaterialInstance::RemoveLayerParameterIndex(int32 Index)
{
	// The pending caches of this instance and of the instances derived from it read the parameters written below.
	UE::Materials::GetMaterialBuildHost().AsyncCache_CancelForEdit(*this);

	FStaticParameterSetEditorOnlyData* EditorOnlyStaticParameters = UE::Materials::GetMaterialEditorOnlyDataHost().GetMaterialInstanceStaticParameters(*this);
	RemoveLayerParameterIndicesArray(ScalarParameterValues, Index);
	RemoveLayerParameterIndicesArray(VectorParameterValues, Index);
	RemoveLayerParameterIndicesArray(DoubleVectorParameterValues, Index);
	RemoveLayerParameterIndicesArray(TextureParameterValues, Index);
	RemoveLayerParameterIndicesArray(TextureCollectionParameterValues, Index);
	RemoveLayerParameterIndicesArray(ParameterCollectionParameterValues, Index);
	RemoveLayerParameterIndicesArray(RuntimeVirtualTextureParameterValues, Index);
	RemoveLayerParameterIndicesArray(SparseVolumeTextureParameterValues, Index);
	RemoveLayerParameterIndicesArray(ToonProfileParameterValues, Index);
	RemoveLayerParameterIndicesArray(MaterialCacheFieldParameterValues, Index);
	RemoveLayerParameterIndicesArray(FontParameterValues, Index);
	RemoveLayerParameterIndicesArray(StaticParametersRuntime.StaticSwitchParameters, Index);
	if (EditorOnlyStaticParameters)
	{
		RemoveLayerParameterIndicesArray(EditorOnlyStaticParameters->StaticComponentMaskParameters, Index);
	}
}

void UMaterialInstance::RemapLayerParameterIndices(TArray<int32> const& InRemapLayerIndices)
{
	FStaticParameterSetEditorOnlyData* EditorOnlyStaticParameters = UE::Materials::GetMaterialEditorOnlyDataHost().GetMaterialInstanceStaticParameters(*this);
	RemapLayerParameterIndicesArray(ScalarParameterValues, InRemapLayerIndices);
	RemapLayerParameterIndicesArray(VectorParameterValues, InRemapLayerIndices);
	RemapLayerParameterIndicesArray(DoubleVectorParameterValues, InRemapLayerIndices);
	RemapLayerParameterIndicesArray(TextureParameterValues, InRemapLayerIndices);
	RemapLayerParameterIndicesArray(TextureCollectionParameterValues, InRemapLayerIndices);
	RemapLayerParameterIndicesArray(ParameterCollectionParameterValues, InRemapLayerIndices);
	RemapLayerParameterIndicesArray(RuntimeVirtualTextureParameterValues, InRemapLayerIndices);
	RemapLayerParameterIndicesArray(SparseVolumeTextureParameterValues, InRemapLayerIndices);
	RemapLayerParameterIndicesArray(ToonProfileParameterValues, InRemapLayerIndices);
	RemapLayerParameterIndicesArray(MaterialCacheFieldParameterValues, InRemapLayerIndices);
	RemapLayerParameterIndicesArray(FontParameterValues, InRemapLayerIndices);
	RemapLayerParameterIndicesArray(StaticParametersRuntime.StaticSwitchParameters, InRemapLayerIndices);
	if (EditorOnlyStaticParameters)
	{
		RemapLayerParameterIndicesArray(EditorOnlyStaticParameters->StaticComponentMaskParameters, InRemapLayerIndices);
	}
}
#endif // WITH_EDITOR

bool UMaterialInstance::UpdateParameters()
{
#if WITH_EDITOR
	return GetPartial<FMaterialInterfaceExtension>().UpdateParameters();
#else
	return false;
#endif
}
#if WITH_EDITOR
namespace MaterialInstanceReentrance
{
	/**
	 * Material instances whose reentrant flag is set on the current thread. Detects cycles in the material instance graph,
	 * which can only be created at content creation time where the hierarchy can be changed.
	 */
	thread_local TArray<const UMaterialInstance*, TInlineAllocator<8>> ReentrantInstancesOnThread;
}

bool UMaterialInstance::GetReentrantFlagForCurrentThread() const
{
	return MaterialInstanceReentrance::ReentrantInstancesOnThread.Contains(this);
}

void UMaterialInstance::SetReentrantFlagForCurrentThread(bool bValue)
{
	if (bValue)
	{
		MaterialInstanceReentrance::ReentrantInstancesOnThread.Add(this);
	}
	else
	{
		MaterialInstanceReentrance::ReentrantInstancesOnThread.RemoveSingleSwap(this);
	}
}
#endif // WITH_EDITOR


UMaterialInstance::UMaterialInstance(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	bHasStaticPermutationResource = false;
	bLoadedCachedData = false;
	ShadingModels = MSM_Unlit;
}
void UMaterialInstance::PostInitProperties()	
{
	LLM_SCOPE(ELLMTag::MaterialInstance);
	Super::PostInitProperties();
}

// The render proxy must never be wired to a circularly-dependent or MID parent, substitute the default material.
static UMaterialInterface* GetSafeRenderProxyParent(UMaterialInstance* Instance)
{
	UMaterialInterface* SafeParent = Instance->Parent;
	if (SafeParent && (SafeParent->IsDependent_Concurrent(Instance) || SafeParent->IsA<UMaterialInstanceDynamic>()))
	{
		SafeParent = nullptr;
	}
	return SafeParent ? SafeParent : UMaterial::GetDefaultMaterial(MD_Surface);
}

// Tracks the two places a fallback proxy pointer outlives the fetch: scene-proxy construction (per component) and the static-mesh
// DrawStaticElements bake (per FPrimitiveSceneInfo, component-agnostic, so FastGeo/Mass/StateStream are covered). Untrackable bakes
// (non-UPrimitiveComponent proxies, owner-constructed proxies, light functions, Slate material resources) force-materialize instead.
// Not tracked (re-resolve every frame, or assumed to never use runtime-elided MIDs): RVT pages, Lumen captures,
// and the proxy-owned ray-tracing material caches of niche dynamic primitives (Cable, TextRender, LidarPointCloud); field remedy is the mode CVar.
// Accessors expose per-thread state to scene-proxy construction, including inside closed AutoRTFM transactions.
static UE::MaterialInstance::FRenderProxyDependencyContext& GetMutableRenderProxyDependencyContext()
{
	static thread_local UE::MaterialInstance::FRenderProxyDependencyContext Context;
	return Context;
}

#if UE_TEST_MATERIAL_PROXY_ELISION
static uint32& GetMutableUntrackedFallbackRenderProxyFetchCount()
{
	static thread_local uint32 Count;
	return Count;
}
#endif

namespace UE::MaterialInstance
{
	FScopedRenderProxyDependent::FScopedRenderProxyDependent(const IPrimitiveComponent* InConstructingComponent)
		: PreviousContext(GetMutableRenderProxyDependencyContext())
	{
		GetMutableRenderProxyDependencyContext() = FRenderProxyDependencyContext{ .ConstructingComponent = InConstructingComponent };
	}

	FScopedRenderProxyDependent::FScopedRenderProxyDependent(FSceneInterface* InBakingScene, FPrimitiveSceneInfo* InBakingPrimitive)
		: PreviousContext(GetMutableRenderProxyDependencyContext())
	{
		GetMutableRenderProxyDependencyContext() = FRenderProxyDependencyContext{ .BakingScene = InBakingScene, .BakingPrimitive = InBakingPrimitive };
	}

	FScopedRenderProxyDependent::FScopedRenderProxyDependent(EForceMaterializeRenderProxies)
		: PreviousContext(GetMutableRenderProxyDependencyContext())
	{
		GetMutableRenderProxyDependencyContext() = FRenderProxyDependencyContext{ .bForceMaterialize = true };
	}

	FScopedRenderProxyDependent::~FScopedRenderProxyDependent()
	{
		GetMutableRenderProxyDependencyContext() = PreviousContext;
	}

	const FRenderProxyDependencyContext& GetRenderProxyDependencyContext()
	{
		return GetMutableRenderProxyDependencyContext();
	}

#if UE_TEST_MATERIAL_PROXY_ELISION
	uint32 GetUntrackedFallbackRenderProxyFetchCount()
	{
		return GetMutableUntrackedFallbackRenderProxyFetchCount();
	}
#endif
}


void UMaterialInstance::FinishDeferredRenderProxyInitialization()
{
	// A BeginDestroy that ran between the off-thread publication and this drain has already enqueued the proxy's clearing command; wiring after it
	// would recache uniform expressions on a proxy marked for collection, which FMaterialRenderProxy::CacheUniformExpressions treats as fatal.
	if (HasAnyFlags(RF_BeginDestroyed))
	{
		return;
	}

	InitResources();
	FlushFallbackProxyDependents();
}

void UMaterialInstance::FlushFallbackProxyDependents()
{
	check(IsInGameThread());
	TRACE_CPUPROFILER_EVENT_SCOPE(MaterialInstance_FlushFallbackProxyDependents);

	UE::Materials::GetMaterialHost().FlushFallbackProxyDependents(*this);

	// Static-mesh bakes are tracked per primitive on the scenes. Read under the instance mutex after publication, raised there by the bake before its re-read, so no registration is missed.
	bool bNotifyScenes = false;
	{
		UE::TUniqueLock Lock(RenderProxyMutex);
		bNotifyScenes = bRegisteredSceneFallbackDependency;
	}
	if (bNotifyScenes)
	{
		// The scene dependents lock is a plain critical section shared with the render-thread bake, so a closed transaction defers this to commit, after the
		// mutex unlocks registered above (handlers run FIFO).
		UE_AUTORTFM_ONCOMMIT(this)
		{
			const UMaterialInterface* Instances[] = { this };
			UE::Materials::GetMaterialHost().NotifyMaterialFallbackProxiesMaterialized(Instances, /*bInvalidateDependents*/ true);
		};
	}
}

void UMaterialInstance::InitResourcesAfterOverrideCopy()
{
	// Bulk copies bypass the lazily-creating setters: allocate first so InitResources wires the proxy once, then refresh whatever baked the fallback.
	// IsRenderRedundant reads game-thread profile state, so off the game thread materialize conservatively.
	bool bMaterialized = false;
	if (!GetInstanceRenderProxy() && Parent && (!IsInGameThread() || !IsRenderRedundant()))
	{
		bMaterialized = InitializeRenderProxy(ERenderProxyInitMode::Deferred);
	}

	// A BeginDestroy that raced the materialization has already enqueued the proxy's clearing command; wiring after it would recache
	// uniform expressions on a proxy marked for collection, which FMaterialRenderProxy::CacheUniformExpressions treats as fatal.
	if (HasAnyFlags(RF_BeginDestroyed))
	{
		return;
	}

	InitResources();

	if (bMaterialized)
	{
		if (IsInGameThread())
		{
			FlushFallbackProxyDependents();
		}
		else
		{
			UE::MaterialInstance::Private::QueueDeferredFallbackDependentFlush(*this);
		}
	}
}

bool UMaterialInstance::InitializeRenderProxy(ERenderProxyInitMode InitMode)
{
	LLM_SCOPE(ELLMTag::MaterialInstance);
	TRACE_CPUPROFILER_EVENT_SCOPE(MaterialInstance_InitializeRenderProxy);

	// Post-BeginDestroy, a published proxy would miss BeginDestroy's release.
	if (GetInstanceRenderProxy()
		|| HasAnyFlags(RF_ClassDefaultObject | RF_BeginDestroyed)
		|| !FApp::CanEverRenderOrProduceRenderData())
	{
		return false;
	}

	FMaterialInstanceRenderProxy* NewProxy = new FMaterialInstanceRenderProxy(this);

	// Wire the parent before publication so a render-thread fetch never sees a half-wired proxy. Skipped without a parent: the proxy
	// already degrades to the default material on its own, and MIC construction must not pull in UMaterial::GetDefaultMaterial.
	if (Parent)
	{
		NewProxy->InitParentBeforePublish(GetSafeRenderProxyParent(this));
	}

	// The mutex serializes creators (ParallelFor CreateSceneProxy) and BeginDestroy, which snapshots the proxy after RF_BeginDestroyed is set: a
	// publication either precedes that snapshot and gets a clearing command, or sees the flag and gives up. Only the publisher may set
	// bResourceCreated, or a loser could re-set it after the clear and wedge IsReadyForFinishDestroy. In a closed transaction all of this rolls back.
	bool bPublished = false;
	{
		UE::TUniqueLock Lock(RenderProxyMutex);
		if (!RenderProxy && !HasAnyFlags(RF_BeginDestroyed))
		{
			RenderProxy = NewProxy;
			bResourceCreated = true;
			bPublished = true;
		}
	}
	if (!bPublished)
	{
		// Never escaped this scope, so a plain delete is enough.
		delete NewProxy;
		return false;
	}
	CSV_CUSTOM_STAT(MaterialInstance, ProxyMaterializations, 1, ECsvCustomStatOp::Accumulate);

	// Immediate mode (lazy creation from a parameter set) gets no later InitResources, so run the full canonical wiring now.
	// Also without a parent: InitResources substitutes the default material, and a proxy that never reaches it has no uniform buffer to bind.
	if (InitMode == ERenderProxyInitMode::Immediate)
	{
		if (!IsInGameThread())
		{
			// InitResources is game-thread-only: wire what a bake made right here needs now and leave the rest to the frame-start drain. The cache
			// request matters because Nanite shading bins bind the material uniform buffer without the collectors' lazy re-check.
			if (!Parent)
			{
				NewProxy->GameThread_SetParent(GetSafeRenderProxyParent(this));
			}
			NewProxy->GameThread_UpdateCachedData(GetCachedInstanceData());
			NewProxy->CacheUniformExpressions_GameThread(/*bRecreateUniformBuffer*/ false);
			UE::MaterialInstance::Private::QueueDeferredRenderProxyInitialization(*this);
			return true;
		}

		InitResources();

		// Unconditional: a pre-publish fetch can set the fallback flag concurrently, and the flush only touches registered dependents.
		FlushFallbackProxyDependents();
	}
	return true;
}

#if WITH_EDITOR
// Parameter updates made while the process could not render returned before creating a proxy, so those dynamic instances would
// render their parent's values. Mirrors the creation sites: constants always, dynamic instances eagerly or once their overrides
// stop being redundant. Proxies that already exist, such as those PostLoad creates, were initialized without their parameters.
static UE::RenderCore::FOnRenderingAvailableRegistration GMaterialInstanceProxiesRenderingAvailable(ERenderingAvailablePhase::Resources, []()
{
	const bool bEagerMIDs = UE::MaterialInstance::GetMIDRenderProxyCreationMode() == UE::MaterialInstance::EMIDRenderProxyCreationMode::Eager;
	auto InitializeProxy = [bEagerMIDs](UMaterialInstance& Instance)
	{
		if (Instance.HasAnyFlags(RF_BeginDestroyed) || (Instance.Parent && !IsValid(Instance.Parent)))
		{
			return;
		}
		if (Instance.GetInstanceRenderProxy())
		{
			// Runs the InitResources the proxy's creator ran without parameters.
			Instance.FinishDeferredRenderProxyInitialization();
			return;
		}
		if (Instance.IsA<UMaterialInstanceDynamic>() && !bEagerMIDs && (!Instance.Parent || Instance.IsRenderRedundant()))
		{
			return;
		}
		Instance.InitializeRenderProxy(UMaterialInstance::ERenderProxyInitMode::Immediate);
	};
	// Every instance walks its parent chain, so shared parents would otherwise be initialized once per descendant.
	TSet<UMaterialInstance*> Initialized;
	UE::RenderCore::RedoForAllObjects<UMaterialInstance>([&InitializeProxy, &Initialized](UMaterialInstance& Instance)
	{
		// Initializing copies the parent's toon profiles, which a parent instance only has once it has a proxy, so parents go first.
		TArray<UMaterialInstance*, TInlineAllocator<8>> ParentChain;
		for (UMaterialInstance* Current = &Instance; IsValid(Current) && !Current->IsTemplate() && !Initialized.Contains(Current) && !ParentChain.Contains(Current); Current = Cast<UMaterialInstance>(Current->Parent))
		{
			ParentChain.Add(Current);
		}
		for (int32 Index = ParentChain.Num() - 1; Index >= 0; --Index)
		{
			Initialized.Add(ParentChain[Index]);
			InitializeProxy(*ParentChain[Index]);
		}
	});
});
#endif // WITH_EDITOR

/**
 * Initializes MI parameters from the game thread.
 */
void GameThread_InitMIParameters(const UMaterialInstance& Instance)
{
	if (Instance.HasAnyFlags(RF_ClassDefaultObject) || !FApp::CanEverRender())
	{
		return;
	}

	FMaterialInstanceRenderProxy* RenderProxy = Instance.GetInstanceRenderProxy();
	if (!RenderProxy)
	{
		return;
	}

	FMaterialInstanceParameterSet ParameterSet;

	// Scalar parameters
	ParameterSet.ScalarParameters.Reserve(Instance.ScalarParameterValues.Num());
	for (const FScalarParameterValue& Parameter : Instance.ScalarParameterValues)
	{
		auto& ParamRef = ParameterSet.ScalarParameters.AddDefaulted_GetRef();
		ParamRef.Info = Parameter.ParameterInfo;
		ParamRef.Value = FScalarParameterValue::GetValue(Parameter);
	}

	// Vector parameters
	ParameterSet.VectorParameters.Reserve(Instance.VectorParameterValues.Num());
	for (const FVectorParameterValue& Parameter : Instance.VectorParameterValues)
	{
		auto& ParamRef = ParameterSet.VectorParameters.AddDefaulted_GetRef();
		ParamRef.Info = Parameter.ParameterInfo;
		ParamRef.Value = FVectorParameterValue::GetValue(Parameter);
	}

	// Double Vector parameters
	ParameterSet.DoubleVectorParameters.Reserve(Instance.DoubleVectorParameterValues.Num());
	for (const FDoubleVectorParameterValue& Parameter : Instance.DoubleVectorParameterValues)
	{
		auto& ParamRef = ParameterSet.DoubleVectorParameters.AddDefaulted_GetRef();
		ParamRef.Info = Parameter.ParameterInfo;
		ParamRef.Value = FDoubleVectorParameterValue::GetValue(Parameter);
	}

	// Texture parameters
	ParameterSet.TextureParameters.Reserve(Instance.TextureParameterValues.Num());
	for (const FTextureParameterValue& Parameter : Instance.TextureParameterValues)
	{
		auto& ParamRef = ParameterSet.TextureParameters.AddDefaulted_GetRef();
		ParamRef.Info = Parameter.ParameterInfo;
		ParamRef.Value = FTextureParameterValue::GetValue(Parameter);
	}

	// Font parameters go into TextureParameters
	if (!Instance.FontParameterValues.IsEmpty())
	{
		ParameterSet.TextureParameters.Reserve(ParameterSet.TextureParameters.Num() + Instance.FontParameterValues.Num());
		for (const FFontParameterValue& Parameter : Instance.FontParameterValues)
		{
			auto& ParamRef = ParameterSet.TextureParameters.AddDefaulted_GetRef();
			ParamRef.Info = Parameter.ParameterInfo;
			ParamRef.Value = FFontParameterValue::GetValue(Parameter);
		}
	}

	ParameterSet.TextureCollectionParameters.Reserve(Instance.TextureCollectionParameterValues.Num());
	for (const FTextureCollectionParameterValue& Parameter : Instance.TextureCollectionParameterValues)
	{
		auto& ParamRef = ParameterSet.TextureCollectionParameters.AddDefaulted_GetRef();
		ParamRef.Info = Parameter.ParameterInfo;
		ParamRef.Value = FTextureCollectionParameterValue::GetValue(Parameter);
	}

	ParameterSet.ParameterCollectionParameters.Reserve(Instance.ParameterCollectionParameterValues.Num());
	for (const FParameterCollectionParameterValue& Parameter : Instance.ParameterCollectionParameterValues)
	{
		auto& ParamRef = ParameterSet.ParameterCollectionParameters.AddDefaulted_GetRef();
		ParamRef.Info = Parameter.ParameterInfo;
		ParamRef.Value = FParameterCollectionParameterValue::GetValue(Parameter);
	}

	// RuntimeVirtualTexture parameters
	ParameterSet.RuntimeVirtualTextureParameters.Reserve(Instance.RuntimeVirtualTextureParameterValues.Num());
	for (const FRuntimeVirtualTextureParameterValue& Parameter : Instance.RuntimeVirtualTextureParameterValues)
	{
		auto& ParamRef = ParameterSet.RuntimeVirtualTextureParameters.AddDefaulted_GetRef();
		ParamRef.Info = Parameter.ParameterInfo;
		ParamRef.Value = FRuntimeVirtualTextureParameterValue::GetValue(Parameter);
	}

	// SparseVolumeTexture parameters
	ParameterSet.SparseVolumeTextureParameters.Reserve(Instance.SparseVolumeTextureParameterValues.Num());
	for (const FSparseVolumeTextureParameterValue& Parameter : Instance.SparseVolumeTextureParameterValues)
	{
		auto& ParamRef = ParameterSet.SparseVolumeTextureParameters.AddDefaulted_GetRef();
		ParamRef.Info = Parameter.ParameterInfo;
		ParamRef.Value = FSparseVolumeTextureParameterValue::GetValue(Parameter);
	}

	// ToonProfile parameters
	if (!Instance.ToonProfileParameterValues.IsEmpty())
	{
		const UE::Materials::FMaterialProfileType* ToonType = Instance.GetPartial<FMaterialInterfaceExtension>().GetToonProfileType();
		ParameterSet.ToonProfileParameters.Reserve(Instance.ToonProfileParameterValues.Num());
		for (const FToonProfileParameterValue& Parameter : Instance.ToonProfileParameterValues)
		{
			auto& ParamRef = ParameterSet.ToonProfileParameters.AddDefaulted_GetRef();
			ParamRef.Info = Parameter.ParameterInfo;
			ParamRef.Value = { ToonType, FToonProfileParameterValue::GetValue(Parameter) };
		}
	}

	// Material cache field parameters
	ParameterSet.MaterialCacheFieldParameters.Reserve(Instance.MaterialCacheFieldParameterValues.Num());
	for (const FMaterialCacheFieldParameterValue& Parameter : Instance.MaterialCacheFieldParameterValues)
	{
		auto& ParamRef = ParameterSet.MaterialCacheFieldParameters.AddDefaulted_GetRef();
		ParamRef.Info = Parameter.ParameterInfo;
		ParamRef.Value = FMaterialCacheFieldParameterValue::GetValue(Parameter);
	}

	FStaticParameterSet StaticParamSet = Instance.GetStaticParameters();
	ParameterSet.StaticSwitchParameters.Reserve(StaticParamSet.StaticSwitchParameters.Num());
	for (const FStaticSwitchParameter& Param : StaticParamSet.StaticSwitchParameters)
	{
		if (Param.IsOverride())
		{
			FMaterialParameterMetadata Result;
			Param.GetValue(Result);
			auto& ParamRef = ParameterSet.StaticSwitchParameters.AddDefaulted_GetRef();
			ParamRef.Info = FHashedMaterialParameterInfo(Param.ParameterInfo);
			ParamRef.Value = Result.Value.AsStaticSwitch();
		}
	}

	ParameterSet.UserSceneTextureOverrides = Instance.UserSceneTextureOverrides;
	ParameterSet.PostProcessBlendableOverrides.bOverrideBlendableLocation = Instance.bOverrideBlendableLocation;
	ParameterSet.PostProcessBlendableOverrides.bOverrideBlendablePriority = Instance.bOverrideBlendablePriority;
	ParameterSet.PostProcessBlendableOverrides.BlendableLocationOverride = Instance.BlendableLocationOverride;
	ParameterSet.PostProcessBlendableOverrides.BlendablePriorityOverride = Instance.BlendablePriorityOverride;

	ENQUEUE_RENDER_COMMAND(InitMIParameters)(
		[RenderProxy, Parameters = MoveTemp(ParameterSet)](FRHICommandListImmediate& RHICmdList) mutable
		{
			RenderProxy->InitMIParameters(Parameters);
		});
}
void UMaterialInstance::InitResources()
{
	// TODO - should merge all of render commands sent to initialize resource into a single command
	// Set the material instance's parent on its resources.
	FMaterialInstanceRenderProxy* LocalRenderProxy = GetInstanceRenderProxy();
	if (LocalRenderProxy)
	{
		UMaterialInterface* SafeParent = GetSafeRenderProxyParent(this);
		LocalRenderProxy->GameThread_SetParent(SafeParent);
		LocalRenderProxy->GameThread_UpdateCachedData(GetCachedInstanceData());
	}

	GameThread_InitMIParameters(*this);
	PropagateDataToMaterialProxy();

	CacheMaterialInstanceUniformExpressions(this);

	// Scene rendering flushes pending uniform-expression cache requests before any fetch, and the request above is queued first, so untracked
	// fetches never bind an unevaluated proxy. Skipped once BeginDestroy ran: the clear IsReadyForFinishDestroy queues must stay the last write into
	// the instance.
	if (LocalRenderProxy && !HasAnyFlags(RF_BeginDestroyed))
	{
		ENQUEUE_RENDER_COMMAND(MarkMaterialInstanceProxyReady)([this, LocalRenderProxy](FRHICommandListImmediate&)
		{
			RenderThreadRenderProxy = LocalRenderProxy;
		});
	}
}

UMaterialInstance::~UMaterialInstance()
{
}

const UMaterial* UMaterialInstance::GetMaterial() const
{
	check(IsInGameThread() || IsInParallelGameThread() || IsAsyncLoading());
	if(GetReentrantFlag())
	{
		return UMaterial::GetDefaultMaterial(MD_Surface);
	}

	FMICReentranceGuard	Guard(this);
	if(Parent)
	{
		return Parent->GetMaterial();
	}
	else
	{
		return UMaterial::GetDefaultMaterial(MD_Surface);
	}
}

const UMaterial* UMaterialInstance::GetMaterial_Concurrent(TMicRecursionGuard RecursionGuard) const
{
	if(!Parent || RecursionGuard.Contains(this))
	{
		return UMaterial::GetDefaultMaterial(MD_Surface);
	}

	RecursionGuard.Set(this);
	return Parent->GetMaterial_Concurrent(RecursionGuard);
}

UMaterial* UMaterialInstance::GetMaterial()
{
	if(GetReentrantFlag())
	{
		return UMaterial::GetDefaultMaterial(MD_Surface);
	}

	FMICReentranceGuard	Guard(this);
	if(Parent)
	{
		return Parent->GetMaterial();
	}
	else
	{
		return UMaterial::GetDefaultMaterial(MD_Surface);
	}
}

void UMaterialInstance::GetMaterialInheritanceChain(FMaterialInheritanceChain& OutChain) const
{
	if (!OutChain.MaterialInstances.Contains(this))
	{
		OutChain.MaterialInstances.Add(this);
		if (!OutChain.CachedExpressionData)
		{
			OutChain.CachedExpressionData = CachedExpressionData.Get();
			OutChain.CachedExpressionDataOwner = this;
		}

		if (Parent)
		{
			return Parent->GetMaterialInheritanceChain(OutChain);
		}
	}

	UMaterial::GetDefaultMaterial(MD_Surface)->GetMaterialInheritanceChain(OutChain);
}

const FMaterialCachedExpressionData& UMaterialInstance::GetCachedExpressionData(TMicRecursionGuard RecursionGuard) const
{
	const FMaterialCachedExpressionData* LocalData = CachedExpressionData.Get();
	if (LocalData)
	{
		return *LocalData;
	}

	if (Parent && !RecursionGuard.Contains(this))
	{
		RecursionGuard.Set(this);
		return Parent->GetCachedExpressionData(RecursionGuard);
	}

	return UMaterial::GetDefaultMaterial(MD_Surface)->GetCachedExpressionData();
}



bool UMaterialInstance::GetParameterOverrideValue(EMaterialParameterType Type, const FMemoryImageMaterialParameterInfo& ParameterInfo, FMaterialParameterMetadata& OutResult) const
{
	bool bResult = false;
	switch (Type)
	{
	case EMaterialParameterType::Scalar: bResult = GameThread_GetParameterValue(ScalarParameterValues, ParameterInfo, OutResult); break;
	case EMaterialParameterType::Vector: bResult = GameThread_GetParameterValue(VectorParameterValues, ParameterInfo, OutResult); break;
	case EMaterialParameterType::DoubleVector: bResult = GameThread_GetParameterValue(DoubleVectorParameterValues, ParameterInfo, OutResult); break;
	case EMaterialParameterType::Texture: bResult = GameThread_GetParameterValue(TextureParameterValues, ParameterInfo, OutResult); break;
	case EMaterialParameterType::TextureCollection: bResult = GameThread_GetParameterValue(TextureCollectionParameterValues, ParameterInfo, OutResult); break;
	case EMaterialParameterType::ParameterCollection: bResult = GameThread_GetParameterValue(ParameterCollectionParameterValues, ParameterInfo, OutResult); break;
	case EMaterialParameterType::RuntimeVirtualTexture: bResult = GameThread_GetParameterValue(RuntimeVirtualTextureParameterValues, ParameterInfo, OutResult); break;
	case EMaterialParameterType::SparseVolumeTexture: bResult = GameThread_GetParameterValue(SparseVolumeTextureParameterValues, ParameterInfo, OutResult); break;
	case EMaterialParameterType::Font: bResult = GameThread_GetParameterValue(FontParameterValues, ParameterInfo, OutResult); break;
	case EMaterialParameterType::ToonProfile: bResult = GameThread_GetParameterValue(ToonProfileParameterValues, ParameterInfo, OutResult); break;
	case EMaterialParameterType::MaterialCacheField: bResult = GameThread_GetParameterValue(MaterialCacheFieldParameterValues, ParameterInfo, OutResult); break;
	case EMaterialParameterType::StaticSwitch: bResult = GameThread_GetParameterValue(StaticParametersRuntime.StaticSwitchParameters, ParameterInfo, OutResult); break;
#if WITH_EDITORONLY_DATA
	case EMaterialParameterType::StaticComponentMask:
		if (const FStaticParameterSetEditorOnlyData* EditorOnlyStaticParameters = UE::Materials::GetMaterialEditorOnlyDataHost().GetMaterialInstanceStaticParameters(*this))
		{
			bResult = GameThread_GetParameterValue(EditorOnlyStaticParameters->StaticComponentMaskParameters, ParameterInfo, OutResult);
		}
		break;
#endif // WITH_EDITORONLY_DATA
	default: checkNoEntry(); break;
	}
	return bResult;
}

bool UMaterialInstance::GetParameterValue(EMaterialParameterType Type, const FMemoryImageMaterialParameterInfo& ParameterInfo, FMaterialParameterMetadata& OutResult, EMaterialGetParameterValueFlags Flags) const
{
	FMaterialInheritanceChain InstanceChain;
	GetMaterialInheritanceChain(InstanceChain);

	bool bResult = false;
	int32 ParamIndex = INDEX_NONE;

	// We always look through Base Material Values for properties, even if overriden
	if (EnumHasAnyFlags(Flags, EMaterialGetParameterValueFlags::CheckNonOverrides))
	{
		const FMaterialCachedExpressionData& UsedExpressionData = InstanceChain.GetCachedExpressionData();
		ParamIndex = UsedExpressionData.FindParameterIndex(Type, ParameterInfo);
		if (ParamIndex != INDEX_NONE)
		{
			UsedExpressionData.FillParameterPropertiesByIndex(Type, ParamIndex, OutResult);
		}
	}

	const bool bCheckInstanceOverrides = EnumHasAnyFlags(Flags, EMaterialGetParameterValueFlags::CheckInstanceOverrides);
	FMemoryImageMaterialParameterInfo CurrentParameterInfo = ParameterInfo;
	bool bHasValidParameter = true;

	// Check instance chain for overriden values
	int32 ParentIndex = 0;
	while (bHasValidParameter && ParentIndex < InstanceChain.MaterialInstances.Num())
	{
		const UMaterialInstance* Instance = InstanceChain.MaterialInstances[ParentIndex];

		// Don't check overrides for Index0, unless CheckInstanceOverrides is set
		if (ParentIndex > 0 || bCheckInstanceOverrides)
		{
			if (Instance->GetParameterOverrideValue(Type, CurrentParameterInfo, OutResult))
			{
#if WITH_EDITORONLY_DATA
				if (ParentIndex == 0)
				{
					// If value was set on this instance, set the override flag
					OutResult.bOverride = true;
				}
#endif
				bResult = true;
				break;
			}
		}

		bHasValidParameter = CurrentParameterInfo.RemapLayerIndex(MakeArrayView(Instance->GetCachedInstanceData().ParentLayerIndexRemap), CurrentParameterInfo);
		ParentIndex++;
	}

	if (!bResult && EnumHasAnyFlags(Flags, EMaterialGetParameterValueFlags::CheckNonOverrides) && ParamIndex != INDEX_NONE)
	{
		// We already have properties. Get value.
		const FMaterialCachedExpressionData& UsedExpressionData = InstanceChain.GetCachedExpressionData();
		UsedExpressionData.FillParameterValueByIndex(Type, ParamIndex, OutResult, InstanceChain.GetCachedExpressionDataOwner());
		bResult = true;
	}

	return bResult;
}

static FName NAME_RefractionDepthBias("RefractionDepthBias");
static FName NAME_RefractionBias("RefractionBias");
bool UMaterialInstance::GetRefractionSettings(float& OutBiasValue) const
{
	bool bFoundAValue = false;

	FMaterialParameterInfo ParamInfo;
	if( GetLinkerUEVersion() >= VER_UE4_REFRACTION_BIAS_TO_REFRACTION_DEPTH_BIAS )
	{
		ParamInfo.Name = NAME_RefractionDepthBias;
	}
	else
	{
		ParamInfo.Name = NAME_RefractionBias;
	}

	const FScalarParameterValue* BiasParameterValue = GameThread_FindParameterByName(ScalarParameterValues, ParamInfo);
	if (BiasParameterValue)
	{
		OutBiasValue = BiasParameterValue->ParameterValue;
		return true;
	}
	else if(Parent)
	{
		return Parent->GetRefractionSettings(OutBiasValue);
	}
	else
	{
		return false;
	}
}

bool UMaterialInstance::GetUserSceneTextureOverride(FName& InOutName) const
{
	// Number of overrides possible is small (maximum 6, in most practical cases 1 or 2), and FName comparison cheap,
	// so the assumption is that an array search will be cheaper than the overhead of going through a hash lookup.
	// Plus an array takes half the space of THashedMaterialParameterMap, saving memory.
	for (const FUserSceneTextureOverride& Override : UserSceneTextureOverrides)
	{
		if (Override.Key == InOutName)
		{
			InOutName = Override.Value;
			return true;
		}
	}

	if (Parent)
	{
		return Parent->GetUserSceneTextureOverride(InOutName);
	}
	else
	{
		return false;
	}
}

EBlendableLocation UMaterialInstance::GetBlendableLocation(const UMaterial* Base) const
{
	check(Base);

	// Replacing Tonemapper can't be overridden from
	if (Base->BlendableLocation == BL_ReplacingTonemapper)
	{
		return BL_ReplacingTonemapper;
	}

	// Replacing Tonemapper can't be overridden to
	if (bOverrideBlendableLocation && BlendableLocationOverride != BL_ReplacingTonemapper)
	{
		return BlendableLocationOverride;
	}
	else if (Parent)
	{
		return Parent->GetBlendableLocation(Base);
	}
	else
	{
		return Base->BlendableLocation;
	}
}

int32 UMaterialInstance::GetBlendablePriority(const UMaterial* Base) const
{
	check(Base);
	if (bOverrideBlendablePriority)
	{
		return BlendablePriorityOverride;
	}
	else if (Parent)
	{
		return Parent->GetBlendablePriority(Base);
	}
	else
	{
		return Base->BlendablePriority;
	}
}

void UMaterialInstance::GetTextureExpressionValues(const FMaterialResource* MaterialResource, TArray<UTexture*>& OutTextures, TArray<TArray<int32>>* OutIndices, bool bIncludeTextureCollections, bool bAllowOverrides) const
{
	Super::GetTextureExpressionValues(MaterialResource, OutTextures, OutIndices, bIncludeTextureCollections, bAllowOverrides);

#if WITH_EDITOR
	for (int32 i = 0; i < TransientTextureParameterOverrides.Num(); ++i)
	{
		OutTextures.AddUnique(TransientTextureParameterOverrides[i].OverrideTexture);
		OutTextures.AddUnique(TransientTextureParameterOverrides[i].PreviousTexture);
	}
#endif
}

void UMaterialInstance::GetTextureCollectionExpressionValues(const FMaterialResource* MaterialResource, TArray<UTextureCollection*>& OutTextureCollections) const
{
	check(MaterialResource);
	const FMaterialUniformView UniformExpressions = MaterialResource->GetUniforms();

	for (int32 TextureCollectionIndex = 0; TextureCollectionIndex < UniformExpressions.GetNumTextureCollections(); TextureCollectionIndex++)
	{
		UTextureCollection* TextureCollection = nullptr;
		UniformExpressions.GetGameThreadTextureCollectionValue(TextureCollectionIndex, this, *MaterialResource, TextureCollection);

		if (TextureCollection)
		{
			OutTextureCollections.AddUnique(TextureCollection);
		}
	}
}

void UMaterialInstance::GetUsedTextures(TArray<UTexture*>& OutTextures, TOptional<EMaterialQualityLevel::Type> InSpecificQualityLevel, TOptional<EShaderPlatform> InSpecificShaderPlatform) const
{
	FinishPendingShaderMaps();

	OutTextures.Empty();

	// Do not care if we're running dedicated server
	if (!FPlatformProperties::IsServerOnly())
	{
		const FInt32Range QualityLevelRange = BuildQualityLevelRange(InSpecificQualityLevel);
		const FInt32Range ShaderPlatformRange = BuildShaderPlatformRange(InSpecificShaderPlatform);

		const UMaterial* BaseMaterial = GetMaterial();
		const UMaterialInstance* MaterialInstanceToUse = this;

		if (BaseMaterial && !BaseMaterial->IsDefaultMaterial())
		{
			// Walk up the material instance chain to the first parent that has static parameters
			while (MaterialInstanceToUse && !MaterialInstanceToUse->bHasStaticPermutationResource)
			{
				MaterialInstanceToUse = Cast<const UMaterialInstance>(MaterialInstanceToUse->Parent);
			}

			// Use the uniform expressions from the lowest material instance with static parameters in the chain, if one exists
			const UMaterialInterface* MaterialToUse = (MaterialInstanceToUse && MaterialInstanceToUse->bHasStaticPermutationResource) ? (const UMaterialInterface*)MaterialInstanceToUse : (const UMaterialInterface*)BaseMaterial;

			TArray<const FMaterialResource*, TInlineAllocator<4>> MatchedResources = GetMaterialResources(MaterialToUse, QualityLevelRange, ShaderPlatformRange);

			for (const FMaterialResource* CurrentResource : MatchedResources)
			{
				constexpr bool bIncludeTextureCollections = true;
				constexpr bool bAllowOverrides = true;
				GetTextureExpressionValues(CurrentResource, OutTextures, nullptr, bIncludeTextureCollections, bAllowOverrides);
			}
		}
		else
		{
			// If the material instance has no material, use the default material.
			UMaterial::GetDefaultMaterial(MD_Surface)->GetUsedTextures(OutTextures, InSpecificQualityLevel, InSpecificShaderPlatform);
		}
	}
}

#if !(UE_BUILD_SHIPPING || UE_BUILD_TEST)
void UMaterialInstance::LogMaterialsAndTextures(FOutputDevice& Ar, int32 Indent) const
{
	const EMaterialQualityLevel::Type QualityLevel = GetCachedMaterialQualityLevel();
	const ERHIFeatureLevel::Type FeatureLevel = GMaxRHIFeatureLevel;

	Ar.Logf(TEXT("%sMaterialInstance: %s"), FCString::Tab(Indent), *GetName());

	if (FPlatformProperties::IsServerOnly())
	{
		Ar.Logf(TEXT("%sNo Textures: IsServerOnly"), FCString::Tab(Indent + 1));
	}
	else
	{
		const UMaterialInstance* MaterialInstanceToUse = nullptr;
		const UMaterial* MaterialToUse = nullptr;

		const UMaterialInterface* CurrentMaterialInterface = this;
		{
			TSet<const UMaterialInterface*> MaterialParents;

			// Walk up the parent chain to the materials to use.
			while (CurrentMaterialInterface && !MaterialParents.Contains(CurrentMaterialInterface))
			{
				MaterialParents.Add(CurrentMaterialInterface);

				const UMaterialInstance* CurrentMaterialInstance = Cast<const UMaterialInstance>(CurrentMaterialInterface);
				const UMaterial* CurrentMaterial = Cast<const UMaterial>(CurrentMaterialInterface);

				// The parent material is the first parent of this class.
				if (!MaterialToUse && CurrentMaterial)
				{
					MaterialToUse = CurrentMaterial;
				}

				if (!MaterialInstanceToUse && CurrentMaterialInstance && CurrentMaterialInstance->bHasStaticPermutationResource)
				{
					MaterialInstanceToUse = CurrentMaterialInstance;
				}

				CurrentMaterialInterface = CurrentMaterialInstance ? ToRawPtr(CurrentMaterialInstance->Parent) : nullptr;
			}
		}

		if (CurrentMaterialInterface)
		{
			Ar.Logf(TEXT("%sNo Textures : Cycling Parent Loop"), FCString::Tab(Indent + 1));
		}
		else if (MaterialInstanceToUse)
		{
			const FMaterialResource* MaterialResource = FindMaterialResource(MaterialInstanceToUse->StaticPermutationMaterialResources, GetFeatureLevelShaderPlatform_Checked(FeatureLevel), QualityLevel, true);
			if (MaterialResource)
			{
				if (MaterialResource->HasValidGameThreadShaderMap())
				{
					TArray<UTexture*> Textures;
					constexpr bool bIncludeTextureCollections = false;
					constexpr bool bAllowOverrides = true;
					GetTextureExpressionValues(MaterialResource, Textures, nullptr, bIncludeTextureCollections, bAllowOverrides);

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
		else if (MaterialToUse)
		{
			MaterialToUse->LogMaterialsAndTextures(Ar, Indent + 1);
		}
		else
		{
			Ar.Logf(TEXT("%sNo Textures : No Material Found"), FCString::Tab(Indent + 1));
		}
	}
}
#endif // !(UE_BUILD_SHIPPING || UE_BUILD_TEST)

// Deprecated in 5.7
void UMaterialInstance::ValidateTextureOverrides(ERHIFeatureLevel::Type InFeatureLevel) const
{
	return ValidateTextureOverrides(GetFeatureLevelShaderPlatform_Checked(InFeatureLevel));
}

void UMaterialInstance::ValidateTextureOverrides(EShaderPlatform InShaderPlatform) const
{
	if (!(IsInGameThread() || IsAsyncLoading() || UE::IsSavingPackage()))
	{
		// Fatal to call getmaterial in a non-game thread or async loading
		return;
	}

	const UMaterial* Material = GetMaterial_Concurrent();
	const FMaterialResource* CurrentResource = Material->GetMaterialResource(InShaderPlatform);
	const bool bShouldValidateVTUsage = UseVirtualTexturing(GMaxRHIShaderPlatform);

	if (!CurrentResource)
	{
		return;
	}

	FString MaterialName;
	GetName(MaterialName);

	for (uint32 TypeIndex = 0; TypeIndex < NumMaterialTextureParameterTypes; ++TypeIndex)
	{
		const EMaterialTextureParameterType ParameterType = (EMaterialTextureParameterType)TypeIndex;
		
		// SVT currently do not derive from UTexture and checking for GetMaterialType() validity is not necessary here because SVT are always MCT_SparseVolumeTexture.
		if (ParameterType == EMaterialTextureParameterType::SparseVolume)
		{
			continue;
		}

		for (const FMaterialTextureParameterInfo& TextureInfo : CurrentResource->GetUniformTextureExpressions(ParameterType))
		{
			UTexture* Texture = nullptr;
			TextureInfo.GetGameThreadTextureValue(this, *CurrentResource, Texture);
			if (Texture)
			{
				const EMaterialValueType TextureType = Texture->GetMaterialType();
				switch (ParameterType)
				{
				case EMaterialTextureParameterType::Standard2D:
					if (!(TextureType & (MCT_Texture2D | MCT_TextureExternal | MCT_TextureVirtual)))
					{
						UE_LOGF(LogMaterial, Error, "MaterialInstance \"%ls\" parameter '%ls' assigned texture \"%ls\" has invalid type, required 2D texture", *MaterialName, *TextureInfo.GetParameterName().ToString(), *Texture->GetName());
					}
					else if (bShouldValidateVTUsage && (TextureType & MCT_TextureVirtual))
					{
						UE_LOGF(LogMaterial, Error, "MaterialInstance \"%ls\" parameter '%ls' assigned texture \"%ls\" requires non-virtual texture", *MaterialName, *TextureInfo.GetParameterName().ToString(), *Texture->GetName());
					}
					break;
				case EMaterialTextureParameterType::Cube:
					if (!(TextureType & MCT_TextureCube))
					{
						UE_LOGF(LogMaterial, Error, "MaterialInstance \"%ls\" parameter '%ls' assigned texture \"%ls\" has invalid type, required Cube texture", *MaterialName, *TextureInfo.GetParameterName().ToString(), *Texture->GetName());
					}
					break;
				case EMaterialTextureParameterType::Array2D:
					if (!(TextureType & MCT_Texture2DArray))
					{
						UE_LOGF(LogMaterial, Error, "MaterialInstance \"%ls\" parameter '%ls' assigned texture \"%ls\" has invalid type, required texture array", *MaterialName, *TextureInfo.GetParameterName().ToString(), *Texture->GetName());
					}
					break;
				case EMaterialTextureParameterType::ArrayCube:
					if (!(TextureType & MCT_TextureCubeArray))
					{
						UE_LOGF(LogMaterial, Error, "MaterialInstance \"%ls\" parameter '%ls' assigned texture \"%ls\" has invalid type, required texture cube array", *MaterialName, *TextureInfo.GetParameterName().ToString(), *Texture->GetName());
					}
					break;
				case EMaterialTextureParameterType::Volume:
					if (!(TextureType & MCT_VolumeTexture))
					{
						UE_LOGF(LogMaterial, Error, "MaterialInstance \"%ls\" parameter '%ls' assigned texture \"%ls\" has invalid type, required Volume texture", *MaterialName, *TextureInfo.GetParameterName().ToString(), *Texture->GetName());
					}
					break;
				case EMaterialTextureParameterType::Virtual:
					if (!(TextureType & (MCT_Texture2D | MCT_TextureExternal | MCT_TextureVirtual)))
					{
						UE_LOGF(LogMaterial, Error, "MaterialInstance \"%ls\" parameter '%ls' assigned texture \"%ls\" has invalid type, required 2D texture", *MaterialName, *TextureInfo.GetParameterName().ToString(), *Texture->GetName());
					}
					else if (bShouldValidateVTUsage && !(TextureType & MCT_TextureVirtual))
					{
						UE_LOGF(LogMaterial, Error, "MaterialInstance \"%ls\" parameter '%ls' assigned texture \"%ls\" requires virtual texture", *MaterialName, *TextureInfo.GetParameterName().ToString(), *Texture->GetName());
					}
					break;
				default:
					checkNoEntry();
					break;
				}
			}
		}
	}
}

void UMaterialInstance::GetUsedTexturesAndIndices(TArray<UTexture*>& OutTextures, TArray< TArray<int32> >& OutIndices, EMaterialQualityLevel::Type QualityLevel, EShaderPlatform InShaderPlatform) const
{
	FinishPendingShaderMaps();

	OutTextures.Empty();
	OutIndices.Empty();

	if (!FPlatformProperties::IsServerOnly())
	{
		const UMaterialInstance* MaterialInstanceToUse = this;
		// Walk up the material instance chain to the first parent that has static parameters
		while (MaterialInstanceToUse && !MaterialInstanceToUse->bHasStaticPermutationResource)
		{
			MaterialInstanceToUse = Cast<const UMaterialInstance>(MaterialInstanceToUse->Parent);
		}

		if (MaterialInstanceToUse && MaterialInstanceToUse->bHasStaticPermutationResource)
		{
			const FMaterialResource* CurrentResource = FindMaterialResource(MaterialInstanceToUse->StaticPermutationMaterialResources, InShaderPlatform, QualityLevel, true);
			if (CurrentResource)
			{
				constexpr bool bIncludeTextureCollections = false;
				constexpr bool bAllowOverrides = true;
				GetTextureExpressionValues(CurrentResource, OutTextures, &OutIndices, bIncludeTextureCollections, bAllowOverrides);
			}
		}
		else // Use the uniform expressions from the base material
		{ 
			const UMaterial* Material = GetMaterial();
			if (Material)
			{
				const FMaterialResource* MaterialResource = Material->GetMaterialResource(InShaderPlatform, QualityLevel);
				if( MaterialResource )
				{
					constexpr bool bIncludeTextureCollections = false;
					constexpr bool bAllowOverrides = true;
					GetTextureExpressionValues(MaterialResource, OutTextures, &OutIndices, bIncludeTextureCollections, bAllowOverrides);
				}
			}
			else // If the material instance has no material, use the default material.
			{
				UMaterial::GetDefaultMaterial(MD_Surface)->GetUsedTexturesAndIndices(OutTextures, OutIndices, QualityLevel, InShaderPlatform);
			}
		}
	}
}

void UMaterialInstance::OverrideTexture(const UTexture* InTextureToOverride, UTexture* OverrideTexture, ERHIFeatureLevel::Type InFeatureLevel)
{
#if WITH_EDITOR
	FinishPendingShaderMaps();

	FMaterialResource* SourceMaterialResource = nullptr;
	if (bHasStaticPermutationResource)
	{
		SourceMaterialResource = GetMaterialResource(GetFeatureLevelShaderPlatform_Checked(InFeatureLevel));
	}
	else
	{
		//@todo - this isn't handling chained MIC's correctly, where a parent in the chain has static parameters
		UMaterial* Material = GetMaterial();
		SourceMaterialResource = Material->GetMaterialResource(GetFeatureLevelShaderPlatform_Checked(InFeatureLevel));
	}

	if (SourceMaterialResource)
	{
		bool bShouldRecacheMaterialExpressions = false;
		for (int32 TypeIndex = 0; TypeIndex < NumMaterialTextureParameterTypes; TypeIndex++)
		{
			const TArrayView<const FMaterialTextureParameterInfo> Parameters = SourceMaterialResource->GetUniformTextureExpressions((EMaterialTextureParameterType)TypeIndex);
			// Iterate over each of the material's texture expressions.
			for (int32 i = 0; i < Parameters.Num(); ++i)
			{
				const FMaterialTextureParameterInfo& Parameter = Parameters[i];

				// Evaluate the expression in terms of this material instance.
				UTexture* Texture = NULL;
				Parameter.GetGameThreadTextureValue(this, *SourceMaterialResource, Texture);
				if (Texture != NULL && Texture == InTextureToOverride)
				{
					// Override this texture!
					SourceMaterialResource->TransientOverrides.SetTextureOverride((EMaterialTextureParameterType)TypeIndex, Parameter, OverrideTexture);
					bShouldRecacheMaterialExpressions = true;
				}
			}
		}

		if (bShouldRecacheMaterialExpressions)
		{
			RecacheUniformExpressions(false);
		}
	}

	// Override texture parameters as well
	OverrideTextureParameterValue(InTextureToOverride, OverrideTexture);
#endif // #if WITH_EDITOR
}

extern bool ShouldRecacheMaterialExpressions(const FMaterialResource* Resource, const FHashedMaterialParameterInfo& ParameterInfo);

void UMaterialInstance::SetNumericParameterDefault(EMaterialParameterType Type, const FHashedMaterialParameterInfo& ParameterInfo, const UE::Shader::FValue& Value, EShaderPlatform InShaderPlatform)
{
#if WITH_EDITOR
	if (bHasStaticPermutationResource)
	{
		FMaterialResource* SourceMaterialResource = GetMaterialResource(InShaderPlatform);
		if (SourceMaterialResource)
		{
			SourceMaterialResource->TransientOverrides.SetNumericOverride(Type, ParameterInfo, Value);
			if (ShouldRecacheMaterialExpressions(SourceMaterialResource, ParameterInfo))
			{
				RecacheUniformExpressions(false);
			}
		}
	}
#endif // #if WITH_EDITOR
}

void UMaterialInstance::ClearNumericParameterDefault(EMaterialParameterType Type, const FHashedMaterialParameterInfo& ParameterInfo, EShaderPlatform InShaderPlatform)
{
#if WITH_EDITOR
	if (bHasStaticPermutationResource)
	{
		FMaterialResource* SourceMaterialResource = GetMaterialResource(InShaderPlatform);
		if (SourceMaterialResource)
		{
			SourceMaterialResource->TransientOverrides.ClearNumericOverride(Type, ParameterInfo);
			if (ShouldRecacheMaterialExpressions(SourceMaterialResource, ParameterInfo))
			{
				RecacheUniformExpressions(false);
			}
		}
	}
#endif // #if WITH_EDITOR
}

uint32 UMaterialInstance::GetUsageFlags() const
{
	return UsageFlags;
}

bool UMaterialInstance::GetUsageByFlag(EMaterialUsage Usage) const
{
	return (UsageFlags & (1u << Usage)) != 0;
}

void UMaterialInstance::SetUsageByFlag(EMaterialUsage Usage, bool NewValue)
{
	BasePropertyOverrides.bOverride_UsageFlags |= 1u << Usage;

	if (NewValue)
	{
		BasePropertyOverrides.UsageFlags |= 1u << Usage;
		UsageFlags |= 1u << Usage;
	}
	else
	{
		BasePropertyOverrides.UsageFlags &= ~(1u << Usage);
		UsageFlags &= ~(1u << Usage);
	}
}



bool UMaterialInstance::SetMaterialUsage(EMaterialUsage Usage)
{
	UMaterial* Material = GetMaterial();
	if (Material == nullptr)
	{
		return false;
	}

	// Material usage is only relevant for materials that can be applied onto a mesh / use with different vertex factories.
	const EMaterialDomain MaterialDomain = Material->MaterialDomain;
	if (MaterialDomain != MD_Surface && MaterialDomain != MD_DeferredDecal && MaterialDomain != MD_Volume)
	{
		return false;
	}

	// Check that the material has been flagged for use with the given usage flag.
	if (!GetUsageByFlag(Usage))
	{
		// For materials which do not have their UsageFlags set the DefaultMaterial<type> should be used in game
		// Leaving this GIsEditor ensures that in game on PC will not look different than on the Consoles as we will not be compiling shaders on the fly
		// Using FApp::IsGame is not enough, during UWorld::SendAllEndOfFrameUpdates() it returns false even it PIE is running.
		// Ideally, FApp::IsGame should be revisited, but to avoid causing regressions, we also check for a game session in this process.
		bool bIsGame = FApp::IsGame();
#if WITH_EDITOR
		bIsGame = bIsGame || UE::Materials::GetMaterialHost().IsInProcessGameSessionActive();
#endif
		// Usage flag overrides are not allowed below a final ancestor, so the flag goes on the outermost final ancestor and
		// this instance inherits it. A final instance with no final above it sets its own. A cooked final ancestor, in a
		// cooked editor, can't be saved with the flag, so the instance takes the missing flag path as it would in game.
		UMaterialInstance* UsageTarget = const_cast<UMaterialInstance*>(GetStaticParameterSource());
		const bool bCanSetUsageOnTarget = UsageTarget == this || !UsageTarget->GetPackage()->HasAnyPackageFlags(PKG_Cooked);

		if (GIsEditor && !bIsGame && Material->bAutomaticallySetUsageInEditor && bCanSetUsageOnTarget)
		{
			check(IsInGameThread());
			//Do not warn the user during automation testing
			if (!GIsAutomationTesting)
			{
				UE_LOGF(LogMaterial, Display, "Material %ls needed to set usage flag %ls", *GetPathName(), *GetUsageName(Usage));
			}

#if WITH_EDITOR
			UsageTarget->GetPartial<FMaterialInterfaceExtension>().SetMaterialUsageEditor(static_cast<int32>(Usage));
#endif
		}
		else
		{
			const uint32 UsageFlagBit = (1u << Usage);
			if ((UsageFlagWarnings & UsageFlagBit) == 0)
			{
				UE_LOGF(LogMaterial, Warning, "Material %ls missing usage flag %ls! Default Material will be used in game.", *GetPathName(), *GetUsageName(Usage));

				if (!bCanSetUsageOnTarget)
				{
					UE_LOGF(LogMaterial, Warning, "     Its usage flags come from final '%ls', which is cooked and can't be changed.", *UsageTarget->GetPathName());
				}
				else if (Material->bAutomaticallySetUsageInEditor)
				{
					UE_LOGF(LogMaterial, Warning, "     The material instance will recompile every editor launch until resaved.");
				}

				UsageFlagWarnings |= UsageFlagBit;
			}

			// Return failure if the flag is missing in game, since compiling shaders in game is not supported on some platforms.
			return false;
		}
	}
	return true;
}

void UMaterialInstance::GetDependencies(TSet<UMaterialInterface*>& Dependencies)
{
	if (GetReentrantFlag())
	{
		return;
	}

	Dependencies.Add(this);
	
	if (Parent)
	{
		FMICReentranceGuard	Guard(this);
		Parent->GetDependencies(Dependencies);
	}
}

bool UMaterialInstance::IsDependent(UMaterialInterface* TestDependency)
{
	if(TestDependency == this)
	{
		return true;
	}
	else if(Parent)
	{
		if(GetReentrantFlag())
		{
			return true;
		}

		FMICReentranceGuard	Guard(this);
		return Parent->IsDependent(TestDependency);
	}
	else
	{
		return false;
	}
}

bool UMaterialInstance::IsDependent_Concurrent(UMaterialInterface* TestDependency, TMicRecursionGuard RecursionGuard)
{
	if (TestDependency == this)
	{
		return true;
	}
	else if (Parent)
	{
		if (RecursionGuard.Contains(this))
		{
			return true;
		}

		RecursionGuard.Set(this);
		return Parent->IsDependent_Concurrent(TestDependency, RecursionGuard);
	}
	else
	{
		return false;
	}
}

// Deprecated in 5.7
void UMaterialInstanceDynamic::CopyScalarAndVectorParameters(const UMaterialInterface& SourceMaterialToCopyFrom, ERHIFeatureLevel::Type FeatureLevel)
{
	return CopyScalarAndVectorParameters(SourceMaterialToCopyFrom, GetFeatureLevelShaderPlatform_Checked(FeatureLevel));
}

void UMaterialInstanceDynamic::CopyScalarAndVectorParameters(const UMaterialInterface& SourceMaterialToCopyFrom, EShaderPlatform ShaderPlatform)
{
	check(IsInGameThread());

	FinishPendingShaderMaps();

	// We get the parameter list form the input material, this might be different from the base material
	// because static (bool) parameters can cause some parameters to be hidden
	FMaterialResource* MaterialResource = GetMaterialResource(ShaderPlatform);

	if (MaterialResource)
	{
		// first, clear out all the parameter values
		ClearParameterValuesInternal(EMaterialInstanceClearParameterFlag::Numeric);

		TArrayView<const FMaterialNumericParameterInfo> Array = MaterialResource->GetUniformNumericParameterExpressions();
		for (int32 i = 0, Count = Array.Num(); i < Count; ++i)
		{
			const FMaterialNumericParameterInfo& Parameter = Array[i];

			const UMaterialInterface* CheckMaterial = &SourceMaterialToCopyFrom;
			FMaterialParameterMetadata ParameterValue;
			bool bFoundValue = false;
			while (CheckMaterial)
			{
				const UMaterialInstance* CheckMaterialInstance = Cast<UMaterialInstance>(CheckMaterial);
				if (CheckMaterialInstance)
				{
					if (CheckMaterialInstance->GetParameterOverrideValue(Parameter.ParameterType, Parameter.ParameterInfo, ParameterValue))
					{
						bFoundValue = true;
						break;
					}
					CheckMaterial = CheckMaterialInstance->Parent;
				}
				else
				{
					break;
				}
			}

			if (!bFoundValue)
			{
				const UE::Shader::FValue DefaultValue = MaterialResource->GetUniforms().GetDefaultParameterValue(Parameter.ParameterType, Parameter.DefaultValueOffset);
				ParameterValue.Value = FMaterialParameterValue(Parameter.ParameterType, DefaultValue);
			}

			AddParameterValueInternal(FMaterialParameterInfo(Parameter.ParameterInfo), ParameterValue);
		}

		InitResourcesAfterOverrideCopy();
	}
}

void UMaterialInstanceDynamic::SetNaniteOverride(UMaterialInterface* InMaterial)
{
	NaniteOverrideMaterial.SetOverrideMaterial(InMaterial, true);
}

float UMaterialInstanceDynamic::GetOpacityMaskClipValue() const
{
	return Parent ? Parent->GetOpacityMaskClipValue() : 0.0f;
}

bool UMaterialInstanceDynamic::GetCastDynamicShadowAsMasked() const
{
	return Parent ? Parent->GetCastDynamicShadowAsMasked() : false;
}

EBlendMode UMaterialInstanceDynamic::GetBlendMode() const
{
	return Parent ? Parent->GetBlendMode() : BLEND_Opaque;
}

bool UMaterialInstanceDynamic::IsTwoSided() const
{
	return Parent ? Parent->IsTwoSided() : false;
}

bool UMaterialInstanceDynamic::IsThinSurface() const
{
	return Parent ? Parent->IsThinSurface() : false;
}

bool UMaterialInstanceDynamic::IsTranslucencyWritingVelocity() const
{
	return Parent ? Parent->IsTranslucencyWritingVelocity() : false;
}

bool UMaterialInstanceDynamic::IsDitheredLODTransition() const
{
	return Parent ? Parent->IsDitheredLODTransition() : false;
}

bool UMaterialInstanceDynamic::IsMasked() const
{
	return Parent ? Parent->IsMasked() : false;
}

uint32 UMaterialInstanceDynamic::GetUsageFlags() const
{
	return Parent ? Parent->GetUsageFlags() : 0;
}

bool UMaterialInstanceDynamic::GetUsageByFlag(EMaterialUsage Usage) const
{
	return Parent ? Parent->GetUsageByFlag(Usage) : false;
}

bool UMaterialInstanceDynamic::SetMaterialUsage(EMaterialUsage Usage)
{
	return Parent ? Parent->SetMaterialUsage(Usage) : false;
}

FDisplacementScaling UMaterialInstanceDynamic::GetDisplacementScaling() const
{
	return Parent ? Parent->GetDisplacementScaling() : FDisplacementScaling();
}

bool UMaterialInstanceDynamic::IsDisplacementFadeEnabled() const
{
	return Parent ? Parent->IsDisplacementFadeEnabled() : false;
}

FDisplacementFadeRange UMaterialInstanceDynamic::GetDisplacementFadeRange() const
{
	return Parent ? Parent->GetDisplacementFadeRange() : FDisplacementFadeRange();
}

float UMaterialInstanceDynamic::GetMaxWorldPositionOffsetDisplacement() const
{
	return Parent ? Parent->GetMaxWorldPositionOffsetDisplacement() : 0.0f;
}

bool UMaterialInstanceDynamic::HasPixelAnimation() const
{
	return Parent ? Parent->HasPixelAnimation() : false;
}

FMaterialShadingModelField UMaterialInstanceDynamic::GetShadingModels() const
{
	return Parent ? Parent->GetShadingModels() : MSM_DefaultLit;
}

ETranslucencyLightingMode UMaterialInstanceDynamic::GetTranslucencyLightingMode() const
{
	return Parent ? Parent->GetTranslucencyLightingMode() : TLM_VolumetricNonDirectional;
}

bool UMaterialInstanceDynamic::IsShadingModelFromMaterialExpression() const
{
	return Parent ? Parent->IsShadingModelFromMaterialExpression() : false;
}

void UMaterialInstance::CopyMaterialInstanceParameters(UMaterialInterface* Source)
{
	LLM_SCOPE(ELLMTag::MaterialInstance);
	SCOPE_CYCLE_COUNTER(STAT_MaterialInstance_CopyMatInstParams);

	if ((Source != nullptr) && (Source != this))
	{
		// First, clear out all the parameter values
		ClearParameterValuesInternal();

		//setup some arrays to use
		TArray<FMaterialParameterInfo> OutParameterInfo;
		TArray<FGuid> Guids;

		for (int32 ParameterTypeIndex = 0; ParameterTypeIndex < NumMaterialParameterTypes; ++ParameterTypeIndex)
		{
			const EMaterialParameterType ParameterType = (EMaterialParameterType)ParameterTypeIndex;
			if (!IsStaticMaterialParameter(ParameterType))
			{
				GetAllParameterInfoOfType(ParameterType, OutParameterInfo, Guids);
				ReserveParameterValuesInternal(ParameterType, OutParameterInfo.Num());
				for (const FMaterialParameterInfo& ParameterInfo : OutParameterInfo)
				{
					FMaterialParameterMetadata SourceValue;
					if (Source->GetParameterValue(ParameterType, ParameterInfo, SourceValue))
					{
						AddParameterValueInternal(ParameterInfo, SourceValue, EMaterialSetParameterValueFlags::SetCurveAtlas);
					}
				}
			}
		}
		
		InitResourcesAfterOverrideCopy();

#if WITH_EDITOR
		GetPartial<FMaterialInterfaceExtension>().OnEditorMaterialChanged();
#endif
	}
}

FMaterialResource* UMaterialInstance::GetMaterialResource(EShaderPlatform InShaderPlatform, EMaterialQualityLevel::Type QualityLevel)
{
	if (bHasStaticPermutationResource)
	{
		if (QualityLevel == EMaterialQualityLevel::Num)
		{
			QualityLevel = GetCachedMaterialQualityLevel();
		}
		return FindMaterialResource(StaticPermutationMaterialResources, InShaderPlatform, QualityLevel, true);
	}

	//there was no static permutation resource
	return Parent ? Parent->GetMaterialResource(InShaderPlatform, QualityLevel) : nullptr;
}

bool UMaterialInstance::HasVertexInterpolator() const
{
	return Parent ? Parent->HasVertexInterpolator() : false;
}

bool UMaterialInstance::HasCustomizedUVs() const
{
	return Parent ? Parent->HasCustomizedUVs() : false;
}

bool UMaterialInstance::WritesToRuntimeVirtualTexture() const
{
	return Parent ? Parent->WritesToRuntimeVirtualTexture() : false;
}

bool UMaterialInstance::HasMeshPaintTexture() const
{
	return Parent ? Parent->HasMeshPaintTexture() : false;
}

bool UMaterialInstance::HasCustomPrimitiveData() const
{
	return Parent ? Parent->HasCustomPrimitiveData() : false;
}

const FMaterialResource* UMaterialInstance::GetMaterialResource(EShaderPlatform InShaderPlatform, EMaterialQualityLevel::Type QualityLevel) const
{
	return const_cast<UMaterialInstance*>(this)->GetMaterialResource(InShaderPlatform, QualityLevel);
}

FMaterialRenderProxy* UMaterialInstance::GetRenderProxy() const
{
	return ResolveRenderProxy(/*bIncludeReleasedRenderThreadProxies*/ false);
}



FMaterialRenderProxy* UMaterialInstance::ResolveRenderProxy(bool bIncludeReleasedRenderThreadProxies) const
{
	// BeginDestroy's render command marks the proxy for garbage collection as it releases it; untracked fetches fall back to the parent chain from
	// there instead of binding the released proxy.
	auto GetBindableRenderThreadRenderProxy = [bIncludeReleasedRenderThreadProxies](const UMaterialInstance* Instance) -> FMaterialInstanceRenderProxy*
	{
		FMaterialInstanceRenderProxy* Proxy = Instance->RenderThreadRenderProxy;
		return Proxy && (bIncludeReleasedRenderThreadProxies || !Proxy->IsMarkedForGarbageCollection()) ? Proxy : nullptr;
	};

	const UE::MaterialInstance::FRenderProxyDependencyContext& DependencyContext = UE::MaterialInstance::GetRenderProxyDependencyContext();
	const bool bScoped = DependencyContext.ConstructingComponent || DependencyContext.BakingScene || DependencyContext.bForceMaterialize;
	const bool bGameSide = bScoped || IsInGameThread() || IsInParallelGameThread() || IsInAsyncLoadingThread();
	if (bGameSide)
	{
		if (FMaterialInstanceRenderProxy* Proxy = GetInstanceRenderProxy())
		{
			return Proxy;
		}
	}
	else
	{
		// Untracked render-side fetches (skeletal meshes, ray tracing, Slate) bind without evaluating uniform expressions, so they read only the
		// render-thread-owned copy and never take the mutex a game-thread transaction may hold.
		if (FMaterialInstanceRenderProxy* Proxy = GetBindableRenderThreadRenderProxy(this))
		{
			return Proxy;
		}
	}

	// A baking scope means the returned pointer will be cached: register each proxy-less link so materialization can refresh exactly the affected state.
	if (DependencyContext.bForceMaterialize)
	{
		const_cast<UMaterialInstance*>(this)->InitializeRenderProxy(ERenderProxyInitMode::Immediate);
		if (FMaterialRenderProxy* Proxy = GetInstanceRenderProxy())
		{
			return Proxy;
		}
		// CDO or a never-rendering process: fall through to the untracked fallback walk.
	}
	const bool bTrackDependents = DependencyContext.ConstructingComponent || DependencyContext.BakingScene;

#if UE_TEST_MATERIAL_PROXY_ELISION
	if (!bTrackDependents)
	{
		// Lets FScene::AddPrimitive flag an owner-constructed scene proxy that baked this fallback during its construction.
		++GetMutableUntrackedFallbackRenderProxyFetchCount();
	}
#endif

	// Only tracked hand-outs raise the flags, so per-frame dynamic fetches skip the BeginDestroy purge and the reparent flush. Raised under the
	// instance mutex and released before the registration re-reads the proxy under the dependents lock (see MaterialRenderProxyDependencies.h).
	auto RegisterDependent = [&DependencyContext](const UMaterialInstance* ProxylessInstance)
	{
		{
			UE::TUniqueLock Lock(ProxylessInstance->RenderProxyMutex);
			ProxylessInstance->bProvidedFallbackRenderProxy = true;
			if (DependencyContext.BakingScene)
			{
				ProxylessInstance->bRegisteredSceneFallbackDependency = true;
			}
		}
		UE::Materials::GetMaterialHost().RegisterFallbackProxyDependent(DependencyContext, *ProxylessInstance);
	};

	if (bTrackDependents)
	{
		RegisterDependent(this);
		// Non-UObject primitives (e.g. FastGeo) cannot be tracked by weak pointer; RegisterFallbackProxyDependent materializes on the spot.
		if (FMaterialRenderProxy* Proxy = GetInstanceRenderProxy())
		{
			return Proxy;
		}
	}

	// A MID parent is never wired as a proxy parent (GetSafeRenderProxyParent substitutes the default material), so render the default material
	// here too or materialization would visibly flip the surface. Registered above like any other fallback so a later reparent refreshes the bakes.
	if (Parent && Parent->IsA<UMaterialInstanceDynamic>())
	{
		return UMaterial::GetDefaultMaterial(MD_Surface)->GetRenderProxy();
	}

	// Iterative, depth-capped: reachable from the render thread, so a cyclic parent chain must degrade to the default material, not overflow.
	const UMaterialInterface* Ancestor = Parent;
	for (int32 Depth = 0; Ancestor && Depth < UE::MaterialInstance::MaxParentChainDepth; ++Depth)
	{
		const UMaterialInstance* AncestorInstance = Cast<const UMaterialInstance>(Ancestor);
		if (!AncestorInstance)
		{
			return Ancestor->GetRenderProxy();
		}
		// Untracked render-side callers stay on the render-thread-owned copies for the same reason as above.
		if (FMaterialRenderProxy* AncestorProxy = bGameSide ? AncestorInstance->GetInstanceRenderProxy() : GetBindableRenderThreadRenderProxy(AncestorInstance))
		{
			return AncestorProxy;
		}
		if (bTrackDependents)
		{
			RegisterDependent(AncestorInstance);
			if (FMaterialRenderProxy* AncestorProxy = AncestorInstance->GetInstanceRenderProxy())
			{
				return AncestorProxy;
			}
		}
		Ancestor = AncestorInstance->Parent;
	}

	return UMaterial::GetDefaultMaterial(MD_Surface)->GetRenderProxy();
}

UMaterialInterface* UMaterialInstance::GetNaniteOverride(TMicRecursionGuard RecursionGuard) const
{
	if (NaniteOverrideMaterial.bEnableOverride)
	{
		return NaniteOverrideMaterial.GetOverrideMaterial();
	}
	else if (Parent && !RecursionGuard.Contains(this))
	{
		RecursionGuard.Set(this);
		return Parent->GetNaniteOverride(RecursionGuard);
	}
	else
	{
		return nullptr;
	}
}

USubsurfaceProfile* UMaterialInstance::GetSubsurfaceProfile_Internal() const
{
	checkSlow(IsInGameThread());
	if (bOverrideSubsurfaceProfile)
	{
		return SubsurfaceProfile;
	}

	return Parent ? Parent->GetSubsurfaceProfile_Internal() : nullptr;
}

uint32 UMaterialInstance::NumSubsurfaceProfileRoot_Internal() const
{
	checkSlow(IsInGameThread());
	return Parent ? Parent->NumSubsurfaceProfileRoot_Internal() : 0u;
}

USubsurfaceProfile* UMaterialInstance::GetSubsurfaceProfileRoot_Internal(uint32 Index) const
{
	checkSlow(IsInGameThread());
	return Parent ? Parent->GetSubsurfaceProfileRoot_Internal(Index) : nullptr;
}

USubsurfaceProfile* UMaterialInstance::GetSubsurfaceProfileOverride_Internal() const
{
	// Null when no instance in the chain has an override, as the material's own profiles apply then. An override replaces all of them.
	checkSlow(IsInGameThread());
	if (bOverrideSubsurfaceProfile)
	{
		return SubsurfaceProfile;
	}
	return Parent ? Parent->GetSubsurfaceProfileOverride_Internal() : nullptr;
}

uint32 UMaterialInstance::NumSpecularProfile_Internal() const
{
	checkSlow(IsInGameThread());
	return Parent ? Parent->NumSpecularProfile_Internal() : 0u;
}

USpecularProfile* UMaterialInstance::GetSpecularProfile_Internal(uint32 Index) const
{
	checkSlow(IsInGameThread());
	return Parent ? Parent->GetSpecularProfile_Internal(Index) : nullptr;
}

USpecularProfile* UMaterialInstance::GetSpecularProfileOverride_Internal() const
{
	if (bOverrideSpecularProfile && SpecularProfileOverride)
	{
		return SpecularProfileOverride;
	}
	return Parent ? Parent->GetSpecularProfileOverride_Internal() : nullptr;
}

#if WITH_EDITORONLY_DATA

void UMaterialInterface::GetStaticParameterValues(FStaticParameterSet& OutStaticParameters)
{
	check(IsInGameThread());

#if WITH_EDITOR
	if ((AllowCachingStaticParameterValuesCounter > 0) && CachedStaticParameterValues.IsSet())
	{
		OutStaticParameters = CachedStaticParameterValues.GetValue();
		return;
	}
#endif

	TMap<FMaterialParameterInfo, FMaterialParameterMetadata> ParameterValues;
	for (int32 ParameterTypeIndex = 0; ParameterTypeIndex < NumMaterialParameterTypes; ++ParameterTypeIndex)
	{
		const EMaterialParameterType ParameterType = (EMaterialParameterType)ParameterTypeIndex;
		if (IsStaticMaterialParameter(ParameterType))
		{
			ParameterValues.Reset();
			GetAllParametersOfType(ParameterType, ParameterValues);
			OutStaticParameters.AddParametersOfType(ParameterType, ParameterValues);
		}
	}

	if(UMaterialInstance* MaterialInstance = Cast<UMaterialInstance>(this))
	{
		if (const FStaticParameterSetEditorOnlyData* EditorOnlyStaticParameters = UE::Materials::GetMaterialEditorOnlyDataHost().GetMaterialInstanceStaticParameters(*MaterialInstance))
		{
			OutStaticParameters.EditorOnly.TerrainLayerWeightParameters = EditorOnlyStaticParameters->TerrainLayerWeightParameters;
		}
	}

	FMaterialLayersFunctions MaterialLayers;
	OutStaticParameters.bHasMaterialLayers = GetMaterialLayers(MaterialLayers);
	if (OutStaticParameters.bHasMaterialLayers)
	{
		OutStaticParameters.MaterialLayers = MoveTemp(MaterialLayers.GetRuntime());
		OutStaticParameters.EditorOnly.MaterialLayers = MoveTemp(MaterialLayers.EditorOnly);
	}

	// Only the palette the instance itself declares, parents do not hand theirs down.
	UMaterialInstance const* PaletteInstance = Cast<UMaterialInstance>(this);
	FMaterialLayerPalette const* OwnPalette = PaletteInstance ? PaletteInstance->GetOwnMaterialLayerPalette() : nullptr;
	OutStaticParameters.MaterialLayerPalette = OwnPalette ? *OwnPalette : FMaterialLayerPalette();

#if WITH_EDITOR
	OutStaticParameters.Validate();

	if (AllowCachingStaticParameterValuesCounter > 0)
	{
		CachedStaticParameterValues = OutStaticParameters;
	}
#endif
}
#endif // WITH_EDITORONLY_DATA


void UMaterialInstance::GetAllParametersOfType(EMaterialParameterType Type, TMap<FMaterialParameterInfo, FMaterialParameterMetadata>& OutParameters) const
{
	FMaterialInheritanceChain InstanceChain;
	GetMaterialInheritanceChain(InstanceChain);

	OutParameters.Reset();
	InstanceChain.GetCachedExpressionData().GetAllParametersOfType(Type, OutParameters, InstanceChain.GetCachedExpressionDataOwner());

	TArray<int32, TInlineAllocator<16>> LayerIndexRemap;
	LayerIndexRemap.Empty(GetCachedInstanceData().ParentLayerIndexRemap.Num());
	for (int32 LayerIndex = 0; LayerIndex < GetCachedInstanceData().ParentLayerIndexRemap.Num(); ++LayerIndex)
	{
		LayerIndexRemap.Add(LayerIndex);
	}

	// We walk the inheritance hierarchy backwards to the root, so we keep track of overrides that are set, to avoid setting them again from less-derived instances
	// Alternately could walk the hierarchy starting from the root, but then we'd need an alternate way to track layer index remapping
	TSet<FMaterialParameterInfo, DefaultKeyFuncs<FMaterialParameterInfo>, TInlineSetAllocator<32>> OverridenParameters;

	for (int32 Index = 0; Index < InstanceChain.MaterialInstances.Num(); ++Index)
	{
		const UMaterialInstance* Instance = InstanceChain.MaterialInstances[Index];
		const bool bSetOverride = (Index == 0); // Only set the override flag for parameters overriden by the current material (always at slot0)
		switch (Type)
		{
		case EMaterialParameterType::Scalar: GameThread_ApplyParameterOverrides(Instance->ScalarParameterValues, LayerIndexRemap, bSetOverride, OverridenParameters, OutParameters); break;
		case EMaterialParameterType::Vector: GameThread_ApplyParameterOverrides(Instance->VectorParameterValues, LayerIndexRemap, bSetOverride, OverridenParameters, OutParameters); break;
		case EMaterialParameterType::DoubleVector: GameThread_ApplyParameterOverrides(Instance->DoubleVectorParameterValues, LayerIndexRemap, bSetOverride, OverridenParameters, OutParameters); break;
		case EMaterialParameterType::Texture: GameThread_ApplyParameterOverrides(Instance->TextureParameterValues, LayerIndexRemap, bSetOverride, OverridenParameters, OutParameters); break;
		case EMaterialParameterType::TextureCollection: GameThread_ApplyParameterOverrides(Instance->TextureCollectionParameterValues, LayerIndexRemap, bSetOverride, OverridenParameters, OutParameters); break;
		case EMaterialParameterType::RuntimeVirtualTexture: GameThread_ApplyParameterOverrides(Instance->RuntimeVirtualTextureParameterValues, LayerIndexRemap, bSetOverride, OverridenParameters, OutParameters); break;
		case EMaterialParameterType::SparseVolumeTexture: GameThread_ApplyParameterOverrides(Instance->SparseVolumeTextureParameterValues, LayerIndexRemap, bSetOverride, OverridenParameters, OutParameters); break;
		case EMaterialParameterType::Font: GameThread_ApplyParameterOverrides(Instance->FontParameterValues, LayerIndexRemap, bSetOverride, OverridenParameters, OutParameters); break;
		case EMaterialParameterType::ParameterCollection: GameThread_ApplyParameterOverrides(Instance->ParameterCollectionParameterValues, LayerIndexRemap, bSetOverride, OverridenParameters, OutParameters); break;
		case EMaterialParameterType::ToonProfile: GameThread_ApplyParameterOverrides(Instance->ToonProfileParameterValues, LayerIndexRemap, bSetOverride, OverridenParameters, OutParameters); break;
		case EMaterialParameterType::MaterialCacheField: GameThread_ApplyParameterOverrides(Instance->MaterialCacheFieldParameterValues, LayerIndexRemap, bSetOverride, OverridenParameters, OutParameters); break;
		case EMaterialParameterType::StaticSwitch: GameThread_ApplyParameterOverrides(Instance->StaticParametersRuntime.StaticSwitchParameters, LayerIndexRemap, bSetOverride, OverridenParameters, OutParameters); break;
#if WITH_EDITORONLY_DATA
		case EMaterialParameterType::StaticComponentMask:
			if (const FStaticParameterSetEditorOnlyData* EditorOnlyStaticParameters = UE::Materials::GetMaterialEditorOnlyDataHost().GetMaterialInstanceStaticParameters(*Instance))
			{
				GameThread_ApplyParameterOverrides(EditorOnlyStaticParameters->StaticComponentMaskParameters, LayerIndexRemap, bSetOverride, OverridenParameters, OutParameters);
			}
			break;
#endif // WITH_EDITORONLY_DATA
		default: checkNoEntry();
		}

		if (Index + 1 < InstanceChain.MaterialInstances.Num())
		{
			const UMaterialInstance* ParentInstance = InstanceChain.MaterialInstances[Index + 1];
			RemapLayersForParent(LayerIndexRemap, ParentInstance->GetCachedInstanceData().ParentLayerIndexRemap.Num(), Instance->GetCachedInstanceData().ParentLayerIndexRemap);
		}
	}
}
#if WITH_EDITORONLY_DATA
bool UMaterialInstance::IterateDependentFunctions(TFunctionRef<bool(UMaterialFunctionInterface*)> Predicate) const
{
	// Important that local function references are listed first so that traversing for a parameter
	// value we always hit the highest material in the hierarchy that can give us a valid value
	if (StaticParametersRuntime.bHasMaterialLayers)
	{
		for (UMaterialFunctionInterface* Layer : StaticParametersRuntime.MaterialLayers.Layers)
		{
			if (Layer)
			{
				if (!Layer->GetPartial<FMaterialFunctionInterfaceEditorFunctions>().IterateDependentFunctions(Predicate))
				{
					return false;
				}
				if (!Predicate(Layer))
				{
					return false;
				}
			}
		}

		for (UMaterialFunctionInterface* Blend : StaticParametersRuntime.MaterialLayers.Blends)
		{
			if (Blend)
			{
				if (!Blend->GetPartial<FMaterialFunctionInterfaceEditorFunctions>().IterateDependentFunctions(Predicate))
				{
					return false;
				}
				if (!Predicate(Blend))
				{
					return false;
				}
			}
		}
	}

	// An edit of a palette entry or of a function it calls must recompile this instance.
	if (!StaticParametersRuntime.MaterialLayerPalette.IterateDependentFunctions(Predicate))
	{
		return false;
	}

	return Parent ? Parent->IterateDependentFunctions(Predicate) : true;
}

void UMaterialInstance::GetDependentFunctions(TArray<UMaterialFunctionInterface*>& DependentFunctions) const
{
	IterateDependentFunctions([&DependentFunctions](UMaterialFunctionInterface* MaterialFunction) -> bool
		{
			DependentFunctions.AddUnique(MaterialFunction);
			return true;
		});
}
#endif // WITH_EDITORONLY_DATA



#if WITH_EDITOR
static void CancelPendingStaticPermutationCaches(TConstArrayView<FMaterialResource*> Resources)
{
	for (FMaterialResource* Resource : Resources)
	{
		if (Resource)
		{
			Resource->CancelSupersededPendingCache();
		}
	}
}

void UMaterialInstance::ForceRecompileForRendering(EMaterialShaderPrecompileMode CompileMode)
{
	GetPartial<FMaterialInterfaceExtension>().ForceRecompileForRendering(CompileMode);
}
#endif // WITH_EDITOR

void UMaterialInstance::InitStaticPermutation(EMaterialShaderPrecompileMode PrecompileMode)
{
#if WITH_EDITOR
	// The pending caches of the instances derived from this one read the overrides and base properties written below.
	UE::Materials::GetMaterialBuildHost().AsyncCache_CancelForEdit(*this);
#endif

	InitStaticPermutationInternal(PrecompileMode);
}

void UMaterialInstance::InitStaticPermutationInternal(EMaterialShaderPrecompileMode PrecompileMode)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(UMaterialInstance::InitStaticPermutation);

#if WITH_EDITOR
	const bool bAddedResourceCacheOwner = UE::Materials::GetMaterialBuildHost().AsyncCache_EnterResourceCacheScope(*this);
	ON_SCOPE_EXIT
	{
		UE::Materials::GetMaterialBuildHost().AsyncCache_LeaveResourceCacheScope(*this, bAddedResourceCacheOwner);
	};
	UE::Materials::GetMaterialBuildHost().AsyncCache_PrepareForResourceCache(*this, false);
	// bHasStaticPermutationResource can turn off below, in which case no new cache supersedes the pending ones.
	CancelPendingStaticPermutationCaches(StaticPermutationMaterialResources);

	// The permutation state below is derived from the stored overrides, so the final rule must hold on them whatever path wrote them
	EnforceFinal();
#endif

	UpdateOverridableBaseProperties();
#if WITH_EDITORONLY_DATA
	if (!GetPackage()->HasAnyPackageFlags(PKG_FilterEditorOnly))
	{
		bHasStaticPermutationResource = Parent && (HasStaticParameters() || HasOverridenBaseProperties());
#if WITH_EDITOR
		ValidateStaticPermutationAllowed();
#endif
	}
#else
	// Discard the MI's cooked shadermap - it was compiled against a parent that is no longer available, so its uniform buffer layout is incompatible with WorldGridMaterial's shaders.
	// Even though we already set BlendMode to BLEND_Opaque, GetMaterialResource() would still serve up the MIC's own StaticPermutationMaterialResources (compiled against the missing parent) 
	// while the render proxy uses WorldGridMaterial's uniform buffers.
	// This produces at draw-time a 'FOpaqueBasePassUniformParameters vs TranslucentBasePass' check failure because the two were compiled against different parents. 
	// Clearing the flag makes GetMaterialResource() delegate entirely to Parent (WorldGridMaterial), so shadermap and uniform buffers come from the same source and stay consistent.
	if (!Parent && bHasStaticPermutationResource)
	{
		UE_LOGF(LogMaterial, Error, "MaterialInstance [%ls] clearing bHasStaticPermutationResource to avoid shadermap/blendmode mismatch with default material.", *GetName());
		bHasStaticPermutationResource = false;
	}
#endif // WITH_EDITORONLY_DATA

	FMaterialResourceDeferredDeletionArray ResourcesToFree;

	if ( FApp::CanEverRender() ) 
	{
		// Cache shaders for the current platform to be used for rendering
		CacheResourceShadersForRendering(PrecompileMode, ResourcesToFree);
	}

	FMaterial::DeferredDeleteArray(ResourcesToFree);
}

static void SanitizeBlendMode(TEnumAsByte<EBlendMode>& InBlendMode)
{
	if (InBlendMode == BLEND_TranslucentColoredTransmittance)
	{
		InBlendMode = BLEND_Translucent;
	}
}

void UMaterialInstance::UpdateOverridableBaseProperties()
{
	//Parents base property overrides have to be cached by now.
	//This should be done on PostLoad()
	//Or via an FMaterialUpdateContext when editing.

	if (!Parent)
	{
		OpacityMaskClipValue = 0.0f;
		BlendMode = BLEND_Opaque;
		ShadingModels = MSM_DefaultLit;
		TranslucencyLightingMode = TLM_VolumetricNonDirectional;
		TwoSided = 0;
		bIsThinSurface = false;
		DitheredLODTransition = 0;
		bIsShadingModelFromMaterialExpression = 0;
		bOutputTranslucentVelocity = false;
		bHasPixelAnimation = false;
		bEnableTessellation = false;
		DisplacementScaling = FDisplacementScaling();
		bEnableDisplacementFade = false;
		DisplacementFadeRange = FDisplacementFadeRange();
		MaxWorldPositionOffsetDisplacement = 0.0f;
		bCompatibleWithLumenCardSharing = false;
		UsageFlags = 0;
		return;
	}

	if (BasePropertyOverrides.bOverride_OpacityMaskClipValue)
	{
		OpacityMaskClipValue = BasePropertyOverrides.OpacityMaskClipValue;
	}
	else
	{
		OpacityMaskClipValue = Parent->GetOpacityMaskClipValue();
		BasePropertyOverrides.OpacityMaskClipValue = OpacityMaskClipValue;
	}

	if ( BasePropertyOverrides.bOverride_CastDynamicShadowAsMasked )
	{
		bCastDynamicShadowAsMasked = BasePropertyOverrides.bCastDynamicShadowAsMasked;
	}
	else
	{
		bCastDynamicShadowAsMasked = Parent->GetCastDynamicShadowAsMasked();
		BasePropertyOverrides.bCastDynamicShadowAsMasked = bCastDynamicShadowAsMasked;
	}

	if(BasePropertyOverrides.bOverride_OutputTranslucentVelocity)
	{
		bOutputTranslucentVelocity = BasePropertyOverrides.bOutputTranslucentVelocity;
	}
	else
	{
		bOutputTranslucentVelocity = Parent->IsTranslucencyWritingVelocity();
		BasePropertyOverrides.bOutputTranslucentVelocity = bOutputTranslucentVelocity;
	}

	if (BasePropertyOverrides.bOverride_bHasPixelAnimation)
	{
		bHasPixelAnimation = BasePropertyOverrides.bHasPixelAnimation;
	}
	else
	{
		bHasPixelAnimation = Parent->HasPixelAnimation();
		BasePropertyOverrides.bHasPixelAnimation = bHasPixelAnimation;
	}

	if (BasePropertyOverrides.bOverride_bEnableTessellation)
	{
		bEnableTessellation = BasePropertyOverrides.bEnableTessellation;
	}
	else
	{
		bEnableTessellation = Parent->IsTessellationEnabled();
		BasePropertyOverrides.bEnableTessellation = bEnableTessellation;
	}

	if (BasePropertyOverrides.bOverride_ShadingModel)
	{
		if (BasePropertyOverrides.ShadingModel == MSM_FromMaterialExpression)
		{
			// Can't override using MSM_FromMaterialExpression, simply fall back to parent
			ShadingModels = Parent->GetShadingModels();
			bIsShadingModelFromMaterialExpression = Parent->IsShadingModelFromMaterialExpression();
		}
		else
		{
			// It's only possible to override using a single shading model
			ShadingModels = FMaterialShadingModelField(BasePropertyOverrides.ShadingModel);
			bIsShadingModelFromMaterialExpression = 0;
		}
	}
	else
	{
		ShadingModels = Parent->GetShadingModels();
		bIsShadingModelFromMaterialExpression = Parent->IsShadingModelFromMaterialExpression();

		if (bIsShadingModelFromMaterialExpression)
		{
			BasePropertyOverrides.ShadingModel = MSM_FromMaterialExpression; 
		}
		else
		{
			// When Substrate is enabled, there can be more than one shading model, e.g. Toon tagging Strat and other BSDFs.
			ensure(ShadingModels.CountShadingModels() == 1 || (Substrate::IsSubstrateEnabled() && ShadingModels.HasShadingModel(MSM_Strata)));
			BasePropertyOverrides.ShadingModel = ShadingModels.GetFirstShadingModel(); 
		}
	}

	if (Substrate::IsSubstrateEnabled())
	{
		BasePropertyOverrides.BlendMode = ConvertLegacyBlendMode(BasePropertyOverrides.BlendMode, ShadingModels);
		BlendMode = ConvertLegacyBlendMode(Parent->GetBlendMode(), ShadingModels);
	}
	else
	{
		SanitizeBlendMode(BlendMode);
		SanitizeBlendMode(BasePropertyOverrides.BlendMode);
	}

	if (BasePropertyOverrides.bOverride_BlendMode)
	{
		BlendMode = BasePropertyOverrides.BlendMode;
	}
	else
	{
		BlendMode = Parent->GetBlendMode();
		BasePropertyOverrides.BlendMode = BlendMode;
	}

	if (BasePropertyOverrides.bOverride_TranslucencyLightingMode)
	{
		TranslucencyLightingMode = BasePropertyOverrides.TranslucencyLightingMode;
	}
	else
	{
		TranslucencyLightingMode = Parent->GetTranslucencyLightingMode();
		BasePropertyOverrides.TranslucencyLightingMode = TranslucencyLightingMode;
	}

#if !WITH_EDITOR
	// Filter out ShadingModels field to a current platform settings
	FilterOutPlatformShadingModels(GMaxRHIShaderPlatform, ShadingModels);
#endif

	if (BasePropertyOverrides.bOverride_TwoSided)
	{
		TwoSided = BasePropertyOverrides.TwoSided != 0;
	}
	else
	{
		TwoSided = Parent->IsTwoSided();
		BasePropertyOverrides.TwoSided = TwoSided;
	}

	if (BasePropertyOverrides.bOverride_bIsThinSurface)
	{
		bIsThinSurface = BasePropertyOverrides.bIsThinSurface != 0;
	}
	else
	{
		bIsThinSurface = Parent->IsThinSurface();
		BasePropertyOverrides.bIsThinSurface = bIsThinSurface;
	}

	if (BasePropertyOverrides.bOverride_DitheredLODTransition)
	{
		DitheredLODTransition = BasePropertyOverrides.DitheredLODTransition != 0;
	}
	else
	{
		DitheredLODTransition = Parent->IsDitheredLODTransition();
		BasePropertyOverrides.DitheredLODTransition = DitheredLODTransition;
	}

	if (BasePropertyOverrides.bOverride_DisplacementScaling)
	{
		DisplacementScaling = BasePropertyOverrides.DisplacementScaling;
	}
	else
	{
		DisplacementScaling = Parent->GetDisplacementScaling();
		BasePropertyOverrides.DisplacementScaling = DisplacementScaling;
	}

	if (BasePropertyOverrides.bOverride_bEnableDisplacementFade)
	{
		bEnableDisplacementFade = BasePropertyOverrides.bEnableDisplacementFade;
	}
	else
	{
		bEnableDisplacementFade = Parent->IsDisplacementFadeEnabled();
		BasePropertyOverrides.bEnableDisplacementFade = bEnableDisplacementFade;
	}

	if (BasePropertyOverrides.bOverride_DisplacementFadeRange)
	{
		DisplacementFadeRange = BasePropertyOverrides.DisplacementFadeRange;
	}
	else
	{
		DisplacementFadeRange = Parent->GetDisplacementFadeRange();
		BasePropertyOverrides.DisplacementFadeRange = DisplacementFadeRange;
	}

	if (BasePropertyOverrides.bOverride_MaxWorldPositionOffsetDisplacement)
	{
		MaxWorldPositionOffsetDisplacement = BasePropertyOverrides.MaxWorldPositionOffsetDisplacement;
	}
	else
	{
		MaxWorldPositionOffsetDisplacement = Parent->GetMaxWorldPositionOffsetDisplacement();
		BasePropertyOverrides.MaxWorldPositionOffsetDisplacement = MaxWorldPositionOffsetDisplacement;
	}

	if (BasePropertyOverrides.bOverride_CompatibleWithLumenCardSharing)
	{
		bCompatibleWithLumenCardSharing = BasePropertyOverrides.bCompatibleWithLumenCardSharing;
	}
	else
	{
		bCompatibleWithLumenCardSharing = Parent->IsCompatibleWithLumenCardSharing();
		BasePropertyOverrides.bCompatibleWithLumenCardSharing = bCompatibleWithLumenCardSharing;
	}

	const uint32 ParentUsageFlags = Parent->GetUsageFlags();
	UsageFlags = ParentUsageFlags;
	// Add flags that are overriden and set.
	UsageFlags |= BasePropertyOverrides.bOverride_UsageFlags & BasePropertyOverrides.UsageFlags;
	// Remove flags that are overriden and unset.
	UsageFlags &= ~(BasePropertyOverrides.bOverride_UsageFlags & ~BasePropertyOverrides.UsageFlags);
	// Non overridden flags default to parent value.
	BasePropertyOverrides.UsageFlags |= ~BasePropertyOverrides.bOverride_UsageFlags & ParentUsageFlags;
	// Reset the warning flags.
	UsageFlagWarnings = 0;
}

void UMaterialInstance::GetAllShaderMaps(TArray<FMaterialShaderMap*>& OutShaderMaps)
{
	for (FMaterialResource* CurrentResource : StaticPermutationMaterialResources)
	{
		FMaterialShaderMap* ShaderMap = CurrentResource->GetGameThreadShaderMap();
		OutShaderMaps.Add(ShaderMap);
	}
}

FMaterialResource* UMaterialInstance::AllocatePermutationResource()
{
	return new FMaterialResource();
}

void UMaterialInstance::CacheResourceShadersForRendering(EMaterialShaderPrecompileMode PrecompileMode, FMaterialResourceDeferredDeletionArray& OutResourcesToFree)
{
	BeginCacheResourceShadersForRendering(PrecompileMode, OutResourcesToFree);
	FinishCacheResourceShadersForRendering();
}


void UMaterialInstance::BeginCacheResourceShadersForRendering(EMaterialShaderPrecompileMode PrecompileMode, FMaterialResourceDeferredDeletionArray& OutResourcesToFree)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(UMaterialInstance::BeginCacheResourceShadersForRendering);
	check(IsInGameThread() || IsAsyncLoading());

#if WITH_EDITOR
	const bool bAddedResourceCacheOwner = UE::Materials::GetMaterialBuildHost().AsyncCache_EnterResourceCacheScope(*this);
	ON_SCOPE_EXIT
	{
		UE::Materials::GetMaterialBuildHost().AsyncCache_LeaveResourceCacheScope(*this, bAddedResourceCacheOwner);
	};
	UE::Materials::GetMaterialBuildHost().AsyncCache_PrepareForResourceCache(*this, false);
	UE::Materials::GetMaterialBuildHost().AsyncCache_NotifyResourcesCached(*this);
#endif

	UpdateOverridableBaseProperties();

	if (bHasStaticPermutationResource && FApp::CanEverRender())
	{
		check(IsA(UMaterialInstanceConstant::StaticClass()));
		UMaterial* BaseMaterial = GetMaterial();

		uint32 FeatureLevelsToCompile = GetFeatureLevelsToCompileForRendering();
		const EMaterialQualityLevel::Type ActiveQualityLevel = GetCachedMaterialQualityLevel();

		TArray<FMaterialResource*> ResourcesToCache;
		while (FeatureLevelsToCompile != 0)
		{
			const ERHIFeatureLevel::Type FeatureLevel = (ERHIFeatureLevel::Type)FBitSet::GetAndClearNextBit(FeatureLevelsToCompile);
			const EShaderPlatform ShaderPlatform = GShaderPlatformForFeatureLevel[FeatureLevel];

#if WITH_RUNTIME_FEATURE_LEVEL_SWITCH
			// Skip untargeted feature levels.
			if (AllowRuntimeFeatureLevelSwitch() && FeatureLevel != GetRuntimeSwitchedFeatureLevel())
			{
				continue;
			}
#endif

			// Only cache shaders for the quality level that will actually be used to render
			// In cooked build, there is no shader compilation but this is still needed to
			// register the loaded shadermap
			FMaterialResource* CurrentResource = FindOrCreateMaterialResource(StaticPermutationMaterialResources, BaseMaterial, this, ShaderPlatform, ActiveQualityLevel);
			check(CurrentResource);

			if (IsUsingNewHLSLGenerator())
			{
				// Release resources from unused qualities. For some reason, FindOrCreateMaterialResource checks material quality usage
				// but FindMaterialResource doesn't. The two functions can choose differently if unused quality resources aren't removed.
				// When that happens, stale material resources may be used for rendering and cause troubles
				TArray<bool, TInlineAllocator<EMaterialQualityLevel::Num>> QualityLevelsUsed;
				GetQualityLevelUsage(QualityLevelsUsed, ShaderPlatform);

				for (int32 Index = 0; Index < StaticPermutationMaterialResources.Num(); ++Index)
				{
					FMaterialResource* MaterialResource = StaticPermutationMaterialResources[Index];
					if (MaterialResource != CurrentResource
						&& MaterialResource->GetFeatureLevel() == FeatureLevel
						&& MaterialResource->GetQualityLevel() != EMaterialQualityLevel::Num
						&& !QualityLevelsUsed[MaterialResource->GetQualityLevel()])
					{
						OutResourcesToFree.Add(MaterialResource);
						StaticPermutationMaterialResources.RemoveAtSwap(Index);
						--Index;
					}
				}
			}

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

void UMaterialInstance::FinishCacheResourceShadersForRendering()
{
	TRACE_CPUPROFILER_EVENT_SCOPE(UMaterialInstance::FinishCacheResourceShadersForRendering);

#if WITH_EDITOR
	UE::Materials::IMaterialBuildHost& BuildHost = UE::Materials::GetMaterialBuildHost();
	for (FMaterialResource* MaterialResource : StaticPermutationMaterialResources)
	{
		// Pending resources are finished by the tracker once their asynchronous work is done, instead of blocking on it here.
		if (!BuildHost.AsyncCache_IsPending(*MaterialResource))
		{
			MaterialResource->FinishCacheShaders();
		}
	}
#endif

	TRACE_CPUPROFILER_EVENT_SCOPE(UMaterialInstance::RecacheUniformExpressionsAndInitResources);
	RecacheUniformExpressions(true);
	InitResources();
}

void UMaterialInstance::CacheResourceShadersForRendering(EMaterialShaderPrecompileMode PrecompileMode)
{
	FMaterialResourceDeferredDeletionArray ResourcesToFree;
	CacheResourceShadersForRendering(PrecompileMode, ResourcesToFree);
	FMaterial::DeferredDeleteArray(ResourcesToFree);
}

#if WITH_EDITOR
void UMaterialInstance::CacheResourceShadersForCooking(
	EShaderPlatform ShaderPlatform,
	TArray<FMaterialResourceForCooking>& OutCachedMaterialResources,
	EMaterialShaderPrecompileMode PrecompileMode,
	const ITargetPlatform* TargetPlatform,
	bool bBlocking
)
{
	const bool bAddedResourceCacheOwner = UE::Materials::GetMaterialBuildHost().AsyncCache_EnterResourceCacheScope(*this);
	ON_SCOPE_EXIT
	{
		UE::Materials::GetMaterialBuildHost().AsyncCache_LeaveResourceCacheScope(*this, bAddedResourceCacheOwner);
	};
	UE::Materials::GetMaterialBuildHost().AsyncCache_PrepareForResourceCache(*this, false);

	if (bHasStaticPermutationResource)
	{
		UMaterial* BaseMaterial = GetMaterial();

		TArray<bool, TInlineAllocator<EMaterialQualityLevel::Num> > QualityLevelsUsed;
		GetQualityLevelUsageForCooking(QualityLevelsUsed, ShaderPlatform);

		UMaterialShaderQualitySettings* MaterialShaderQualitySettings = UMaterialShaderQualitySettings::Get();
		const UShaderPlatformQualitySettings* MaterialQualitySettings = MaterialShaderQualitySettings ? MaterialShaderQualitySettings->GetShaderPlatformQualitySettings(ShaderPlatform) : nullptr;
		bool bNeedDefaultQuality = false;

		ERHIFeatureLevel::Type TargetFeatureLevel = GetMaxSupportedFeatureLevel(ShaderPlatform);

		// only new resources need to have CacheShaders() called on them, whereas OutCachedMaterialResources
		// may already contain resources for another shader platform
		TArray<FMaterialResource*> NewResourcesToCache;
		for (int32 QualityLevelIndex = 0; QualityLevelIndex < EMaterialQualityLevel::Num; QualityLevelIndex++)
		{
			// Cache all quality levels actually used
			if (QualityLevelsUsed[QualityLevelIndex])
			{
				FMaterialResource* NewResource = AllocatePermutationResource();
				NewResource->SetMaterial(BaseMaterial, this, ShaderPlatform, (EMaterialQualityLevel::Type)QualityLevelIndex);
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
			FMaterialResource* NewResource = AllocatePermutationResource();
			NewResource->SetMaterial(BaseMaterial, this, ShaderPlatform);
			NewResourcesToCache.Add(NewResource);
		}

		// The editor needs to block if the caching call comes from cook on the fly, where the polling mechanisms are not active.
		// This is important so that the jobs finish and the CacheShadersCompletion() callback is triggered via FinishCacheShaders()!
		if (bBlocking)
		{
			CacheShadersForResources(ShaderPlatform, NewResourcesToCache, PrecompileMode, TargetPlatform);
		}
		else
		{
			// For cooking, we can call the begin function and it will be completed as part of the polling mechanism.
			BeginCacheShadersForResources(ShaderPlatform, NewResourcesToCache, PrecompileMode, TargetPlatform);
		}

		OutCachedMaterialResources.Reserve(NewResourcesToCache.Num() + OutCachedMaterialResources.Num());
		for (FMaterialResource* NewResource : NewResourcesToCache)
		{
			OutCachedMaterialResources.Add({ NewResource , ShaderPlatform });
		}
	}
}
#endif // WITH_EDITOR

namespace MaterialInstanceImpl
{
	void HandleCacheShadersForResourcesErrors(bool bSuccess, EShaderPlatform ShaderPlatform, UMaterialInstance* This, FMaterialResource* CurrentResource)
	{
		if (!bSuccess)
		{
			UMaterial* BaseMaterial = This->GetMaterial();

			FString ErrorString;

			ErrorString += FString::Printf(
				TEXT("Failed to compile Material Instance with Base %s for platform %s, Default Material will be used in game.\n"), 
				BaseMaterial ? *BaseMaterial->GetName() : TEXT("Null"), 
				*LegacyShaderPlatformToShaderFormat(ShaderPlatform).ToString()
				);

#if WITH_EDITOR
			const TArray<FString>& CompileErrors = CurrentResource->GetCompileErrors();
			for (int32 ErrorIndex = 0; ErrorIndex < CompileErrors.Num(); ErrorIndex++)
			{
				ErrorString += FString::Printf(TEXT("	%s\n"), *CompileErrors[ErrorIndex]);
			}
#endif // WITH_EDITOR

			if (ShouldMaterialInstanceLogErrorOnFailure())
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

void UMaterialInstance::CacheShadersForResources(EShaderPlatform ShaderPlatform, const TArray<FMaterialResource*>& ResourcesToCache, EMaterialShaderPrecompileMode PrecompileMode, const ITargetPlatform* TargetPlatform)
{
	UMaterial* BaseMaterial = GetMaterial();
#if WITH_EDITOR
	check(!HasAnyFlags(RF_NeedPostLoad));
	check(BaseMaterial!=nullptr && !BaseMaterial->HasAnyFlags(RF_NeedPostLoad));
	UpdateCachedData();
#endif

	for (int32 ResourceIndex = 0; ResourceIndex < ResourcesToCache.Num(); ResourceIndex++)
	{
		FMaterialResource* CurrentResource = ResourcesToCache[ResourceIndex];

		const bool bSuccess = CurrentResource->CacheShaders(PrecompileMode, TargetPlatform);

		MaterialInstanceImpl::HandleCacheShadersForResourcesErrors(bSuccess, ShaderPlatform, this, CurrentResource);
	}
}

#if WITH_EDITOR

void UMaterialInstance::BeginCacheShadersForResources(EShaderPlatform ShaderPlatform, const TArray<FMaterialResource*>& ResourcesToCache, EMaterialShaderPrecompileMode PrecompileMode, const ITargetPlatform* TargetPlatform)
{
	UMaterial* BaseMaterial = GetMaterial();
	check(!HasAnyFlags(RF_NeedPostLoad));
	check(BaseMaterial != nullptr && !BaseMaterial->HasAnyFlags(RF_NeedPostLoad));
	UpdateCachedData();

	for (int32 ResourceIndex = 0; ResourceIndex < ResourcesToCache.Num(); ResourceIndex++)
	{
		FMaterialResource* CurrentResource = ResourcesToCache[ResourceIndex];

		// Begin async cache shaders that will be polled and completed inside IsCompilationFinished as part of IsCachedCookedPlatformDataLoaded.
		CurrentResource->BeginCacheShaders(PrecompileMode, TargetPlatform,
			[WeakThis = MakeWeakObjectPtr(this), CurrentResource, ShaderPlatform](bool bSuccess)
			{
				if (UMaterialInstance* This = WeakThis.Get())
				{
					MaterialInstanceImpl::HandleCacheShadersForResourcesErrors(bSuccess, ShaderPlatform, This, CurrentResource);
				}
			}
		);
	}
}

#endif

void UMaterialInstance::CacheShaders(EMaterialShaderPrecompileMode CompileMode)
{
	InitStaticPermutation(CompileMode);
}

#if WITH_RUNTIME_FEATURE_LEVEL_SWITCH
int64 UMaterialInstance::ReleaseRuntimeFeatureLevelSwitchShaderCode(EShaderPlatform InactivePlatform)
{
	// Don't test bHasStaticPermutationResource because it could have been previously true even if it's false now.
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
	for (FMaterialResource* PermutationResource : StaticPermutationMaterialResources)
	{
		if (PermutationResource && PermutationResource->GetShaderPlatform() == InactivePlatform)
		{
			if (FMaterialShaderMap* ShaderMap = PermutationResource->GetGameThreadShaderMap())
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

void UMaterialInstance::PreloadRuntimeFeatureLevelSwitchShaderCode(EShaderPlatform TargetPlatform, FGraphEventArray& OutCompletionEvents)
{
	// Shaders are only owned if bHasStaticPermutationResource is true.
	if (!AllowRuntimeFeatureLevelSwitch() || !bHasStaticPermutationResource)
	{
		return;
	}

	// Unlike ReleaseRuntimeFeatureLevelSwitchShaderCode, be careful to avoid redundant preload.
	TSet<FShaderMapResource*, DefaultKeyFuncs<FShaderMapResource*>, TInlineSetAllocator<8>> PreloadedResources;
	for (FMaterialResource* PermutationResource : StaticPermutationMaterialResources)
	{
		if (PermutationResource && PermutationResource->GetShaderPlatform() == TargetPlatform)
		{
			if (FMaterialShaderMap* ShaderMap = PermutationResource->GetGameThreadShaderMap())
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

FGraphEventArray UMaterialInstance::PrecachePSOs(const FPSOPrecacheVertexFactoryDataList& VertexFactoryDataList, const FPSOPrecacheParams& InPreCacheParams, EPSOPrecachePriority Priority, TArray<FMaterialPSOPrecacheRequestID>& OutMaterialPSORequestIDs)
{
	FGraphEventArray GraphEvents;
	if (FApp::CanEverRender() && (PipelineStateCache::IsPSOPrecachingEnabled() || IsPSOShaderPreloadingEnabled()))
	{
		// Make sure material is initialized.
		ConditionalPostLoad();

		if (bHasStaticPermutationResource)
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
				FMaterialResource* StaticPermutationResource = FindMaterialResource(StaticPermutationMaterialResources, GetFeatureLevelShaderPlatform_Checked(FeatureLevel), ActiveQualityLevel, true/*bAllowDefaultMaterial*/);
				if (StaticPermutationResource)
				{
#if WITH_RUNTIME_FEATURE_LEVEL_SWITCH
					// RFLS can produce resources without a shader map if it wasn't cooked for that feature level.
					if (StaticPermutationResource->GetGameThreadShaderMap() == nullptr)
					{
						continue;
					}
#endif
					GraphEvents.Append(StaticPermutationResource->CollectPSOs(VertexFactoryDataList, InPreCacheParams, Priority, OutMaterialPSORequestIDs));
				}
			}
		}
		else if (Parent)
		{
			GraphEvents = Parent->PrecachePSOs(VertexFactoryDataList, InPreCacheParams, Priority, OutMaterialPSORequestIDs);
		}
	}
	return GraphEvents;
}

#if WITH_EDITOR
void UMaterialInstance::CacheGivenTypesForCooking(EShaderPlatform ShaderPlatform, ERHIFeatureLevel::Type FeatureLevel, EMaterialQualityLevel::Type QualityLevel, const TArray<const FVertexFactoryType*>& VFTypes, const TArray<const FShaderPipelineType*> PipelineTypes, const TArray<const FShaderType*>& ShaderTypes)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(UMaterialInstance::CacheGivenTypes);
	const bool bAddedResourceCacheOwner = UE::Materials::GetMaterialBuildHost().AsyncCache_EnterResourceCacheScope(*this);
	ON_SCOPE_EXIT
	{
		UE::Materials::GetMaterialBuildHost().AsyncCache_LeaveResourceCacheScope(*this, bAddedResourceCacheOwner);
	};
	UE::Materials::GetMaterialBuildHost().AsyncCache_PrepareForResourceCache(*this, false);

	if (bHasStaticPermutationResource)
	{
		UMaterial* BaseMaterial = GetMaterial();

		if (QualityLevel == EMaterialQualityLevel::Num)
		{
			QualityLevel = GetCachedMaterialQualityLevel();
		}

		FMaterialResource* CurrentResource = FindOrCreateMaterialResource(StaticPermutationMaterialResources, BaseMaterial, this, ShaderPlatform, QualityLevel);
		check(CurrentResource);

		// Prepare the resource for compilation, but don't compile the completed shader map.
		const bool bSuccess = CurrentResource->CacheShaders(EMaterialShaderPrecompileMode::None);
		if (bSuccess)
		{
			CurrentResource->CacheGivenTypes(VFTypes, PipelineTypes, ShaderTypes);
		}
	}
}
#endif

bool UMaterialInstance::GetMaterialLayers(FMaterialLayersFunctions& OutLayers, TMicRecursionGuard RecursionGuard) const
{
	if (StaticParametersRuntime.bHasMaterialLayers)
	{
		OutLayers.GetRuntime() = StaticParametersRuntime.MaterialLayers;
#if WITH_EDITORONLY_DATA
		const FStaticParameterSetEditorOnlyData* EditorOnlyStaticParameters = UE::Materials::GetMaterialEditorOnlyDataHost().GetMaterialInstanceStaticParameters(*this);

		// cooked materials can strip out material layer information
		if (EditorOnlyStaticParameters && EditorOnlyStaticParameters->MaterialLayers.LayerStates.Num() != 0)
		{
			OutLayers.EditorOnly = EditorOnlyStaticParameters->MaterialLayers;
#if WITH_EDITOR
			OutLayers.Validate();
#endif
		}
		else
		{
			return false;
		}
#endif // WITH_EDITORONLY_DATA
		return true;
	}

	if (Parent)
	{
		if (!RecursionGuard.Contains(this))
		{
			RecursionGuard.Set(this);
			if (Parent->GetMaterialLayers(OutLayers, RecursionGuard))
			{
#if WITH_EDITOR
				// If we got layers from our parent, mark them as linked to our parent
				OutLayers.LinkAllLayersToParent();
#endif // WITH_EDITOR
				return true;
			}
		}
	}
	return false;
}

bool UMaterialInstance::IsComplete() const
{
	bool bComplete = true;
	if (bHasStaticPermutationResource && FApp::CanEverRender())
	{
		check(IsA(UMaterialInstanceConstant::StaticClass()));

		uint32 FeatureLevelsToCompile = GetFeatureLevelsToCompileForRendering();
		const EMaterialQualityLevel::Type ActiveQualityLevel = GetCachedMaterialQualityLevel();

		while (FeatureLevelsToCompile != 0)
		{
			const ERHIFeatureLevel::Type FeatureLevel = (ERHIFeatureLevel::Type)FBitSet::GetAndClearNextBit(FeatureLevelsToCompile);
			const EShaderPlatform ShaderPlatform = GShaderPlatformForFeatureLevel[FeatureLevel];

#if WITH_RUNTIME_FEATURE_LEVEL_SWITCH
			// The inactive feature level doesn't matter.
			if (AllowRuntimeFeatureLevelSwitch() && FeatureLevel != GetRuntimeSwitchedFeatureLevel())
			{
				continue;
			}
#endif

			FMaterialResource* CurrentResource = FindMaterialResource(StaticPermutationMaterialResources, ShaderPlatform, ActiveQualityLevel, true);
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
bool UMaterialInstance::IsCompiling() const
{
	bool bIsCompiling = false;
	if (bHasStaticPermutationResource && FApp::CanEverRender())
	{
		uint32 FeatureLevelsToCompile = GetFeatureLevelsToCompileForRendering();
		const EMaterialQualityLevel::Type ActiveQualityLevel = GetCachedMaterialQualityLevel();

		while (FeatureLevelsToCompile != 0)
		{
			const ERHIFeatureLevel::Type FeatureLevel = (ERHIFeatureLevel::Type)FBitSet::GetAndClearNextBit(FeatureLevelsToCompile);
			const EShaderPlatform ShaderPlatform = GShaderPlatformForFeatureLevel[FeatureLevel];

#if WITH_RUNTIME_FEATURE_LEVEL_SWITCH
			// The inactive feature level doesn't matter.
			if (AllowRuntimeFeatureLevelSwitch() && FeatureLevel != GetRuntimeSwitchedFeatureLevel())
			{
				continue;
			}
#endif

			FMaterialResource* CurrentResource = FindMaterialResource(StaticPermutationMaterialResources, ShaderPlatform, ActiveQualityLevel, true);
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

template <typename ParameterType>
void TrimToOverriddenOnly(TArray<ParameterType>& Parameters)
{
	for (int32 ParameterIndex = Parameters.Num() - 1; ParameterIndex >= 0; ParameterIndex--)
	{
		if (!Parameters[ParameterIndex].bOverride)
		{
			Parameters.RemoveAt(ParameterIndex);
		}
	}
}

#if WITH_EDITOR
void UMaterialInstance::BeginCacheForCookedPlatformData(const ITargetPlatform* TargetPlatform)
{
	UE::Materials::GetMaterialCookHost().MaterialInstance_BeginCacheForCookedPlatformData(*this, TargetPlatform);
}

bool UMaterialInstance::IsCachedCookedPlatformDataLoaded(const ITargetPlatform* TargetPlatform)
{
	return UE::Materials::GetMaterialCookHost().MaterialInstance_IsCachedCookedPlatformDataLoaded(*this, TargetPlatform);
}

void UMaterialInstance::ClearCachedCookedPlatformData(const ITargetPlatform* TargetPlatform)
{
	UE::Materials::GetMaterialCookHost().MaterialInstance_ClearCachedCookedPlatformData(*this, TargetPlatform);
}

void UMaterialInstance::ClearAllCachedCookedPlatformData()
{
	UE::Materials::GetMaterialCookHost().MaterialInstance_ClearAllCachedCookedPlatformData(*this);
}

void UMaterialInstance::AppendCompileStateDebugInfo(FStringBuilderBase& OutDebugInfo) const
{
	UE::Materials::GetMaterialCookHost().MaterialInstance_AppendCompileStateDebugInfo(*this, OutDebugInfo);
}
#endif

void UMaterialInstance::PreSave(FObjectPreSaveContext ObjectSaveContext)
{
	Super::PreSave(ObjectSaveContext);

#if WITH_EDITOR
	UE::Materials::GetMaterialBuildHost().MaterialInstance_PreSaveEditor(*this, ObjectSaveContext);
#endif
}

void UMaterialInstance::Serialize(FArchive& Ar)
{
	LLM_SCOPE(ELLMTag::MaterialInstance);
	SCOPED_LOADTIMER(MaterialInstanceSerializeTime);
	SCOPE_CYCLE_COUNTER(STAT_MaterialInstance_Serialize);

	Ar.UsingCustomVersion(FRenderingObjectVersion::GUID);
	Ar.UsingCustomVersion(FUE5MainStreamObjectVersion::GUID);
	Ar.UsingCustomVersion(FUE5ReleaseStreamObjectVersion::GUID);
	Ar.UsingCustomVersion(FFortniteMainBranchObjectVersion::GUID);
#if WITH_EDITOR
	Ar.UsingCustomVersion(FEditorObjectVersion::GUID);
	Ar.UsingCustomVersion(FReleaseObjectVersion::GUID);
#endif

#if WITH_EDITOR
	if (Ar.IsSaving() && Ar.IsCooking())
	{
		if (ShouldStripUnusedDefaultTextures())
		{
			UpdateReferencedDefaultTextures();
			constexpr bool bKeepProjectPrivateTextures = false;
			StripUnusedDefaultTextures(bKeepProjectPrivateTextures);
		}
		else
		{
			// All textures will be kept in Base materials
			ReferencedDefaultTextures.Empty();
		}
	}
	// Do not serialize the overrides
	ResetAllTextureParameterOverrides();
#endif

	Super::Serialize(Ar);

#if WITH_EDITOR
	if (Ar.CustomVer(FRenderingObjectVersion::GUID) < FRenderingObjectVersion::MaterialAttributeLayerParameters)
	{
		// Material attribute layers parameter refactor fix-up
		for (FScalarParameterValue& Parameter : ScalarParameterValues)
		{
			Parameter.ParameterInfo.Name = Parameter.ParameterName_DEPRECATED;
		}
		for (FVectorParameterValue& Parameter : VectorParameterValues)
		{
			Parameter.ParameterInfo.Name = Parameter.ParameterName_DEPRECATED;
		}
		for (FTextureParameterValue& Parameter : TextureParameterValues)
		{
			Parameter.ParameterInfo.Name = Parameter.ParameterName_DEPRECATED;
		}
		for (FFontParameterValue& Parameter : FontParameterValues)
		{
			Parameter.ParameterInfo.Name = Parameter.ParameterName_DEPRECATED;
		}
	}

	GetPartial<FMaterialInterfaceEditorEvents>().SerializeEditor(Ar);
#endif // WITH_EDITOR

	bool bAllowMissingCachedData = false;
	bool bSavedCachedData = false;
	if (Ar.CustomVer(FUE5MainStreamObjectVersion::GUID) >= FUE5MainStreamObjectVersion::MaterialSavedCachedData)
	{
		// If we have editor data, up-to-date cached data can be regenerated on load
#if WITH_EDITORONLY_DATA
		// we want to save the cached data when cooking or duplicating the object in a cooked game
		const bool bWantToSaveCachedData = Ar.IsCooking();
#else
		// We want to copy the cached data when the material is duplicated either directly or during remote object migration
		const bool bDuplicatingObjectInACookedGame = FPlatformProperties::RequiresCookedData() && (Ar.HasAnyPortFlags(PPF_Duplicate | PPF_AvoidRemoteObjectMigration));
		const bool bWantToSaveCachedData = Ar.IsSaving() && bDuplicatingObjectInACookedGame;

		// Workaround for materials being created by annotation data at runtime not having CachedData
		if (bDuplicatingObjectInACookedGame)
		{
			bAllowMissingCachedData = true;
		}
#endif
		if (bWantToSaveCachedData)
		{
			if (CachedData)
			{
				bSavedCachedData = true;
			}
			else if (!bAllowMissingCachedData)
			{
				if (!Ar.IsObjectReferenceCollector())
				{
					// ClassDefault object is expected to be missing cached data, but in all other cases it should have been created when the material was loaded, in PostLoad
					checkf(HasAllFlags(RF_ClassDefaultObject), TEXT("Trying to save cooked material instance %s, missing CachedExpressionData"), *GetName());
				}
			}
		}

		Ar << bSavedCachedData;
	}
#if WITH_EDITORONLY_DATA
	bool& bLegacySavedCachedData = GetPartial<FMaterialInstanceLegacyCachedData>().bSavedCachedData_DEPRECATED;
	if (Ar.IsLoading() && bLegacySavedCachedData)
	{
		bLegacySavedCachedData = false;
		bSavedCachedData = true;
	}
#endif // WITH_EDITORONLY_DATA

#if !WITH_EDITORONLY_DATA
	ensureMsgf(!Ar.IsLoading() || bSavedCachedData || bAllowMissingCachedData, TEXT("MaterialInstance %s must have saved cached data, if editor-only data is not present"), *GetName());
#endif

	if (bSavedCachedData)
	{
		if (Ar.IsLoading())
		{
			CachedData.Reset(new FMaterialInstanceCachedData());
			bLoadedCachedData = true;
		}
		check(CachedData);
		UScriptStruct* Struct = FMaterialInstanceCachedData::StaticStruct();
		Struct->SerializeTaggedProperties(Ar, (uint8*)CachedData.Get(), Struct, nullptr);
	}

	// Only serialize the static permutation resource if one exists
	if (bHasStaticPermutationResource)
	{
		if (Ar.UEVer() >= VER_UE4_PURGED_FMATERIAL_COMPILE_OUTPUTS)
		{
#if WITH_EDITOR
			if (Ar.CustomVer(FRenderingObjectVersion::GUID) < FRenderingObjectVersion::MaterialAttributeLayerParameters)
			{
				GetPartial<FMaterialInterfaceEditorEvents>().SerializeLegacyStaticParameters(Ar);
			}
			UE::Materials::GetMaterialCookHost().SerializeInlineShaderMapsForCook(*this, Ar, LoadedMaterialResources);
#else
			UE::MaterialInterface::Private::SerializeInlineShaderMaps(Ar, LoadedMaterialResources, GetFName());
#endif
		}
#if WITH_EDITOR
		else
		{
			const bool bLoadedByCookedMaterial = FPlatformProperties::RequiresCookedData() || GetPackage()->bIsCookedForEditor;

			FMaterialResource LegacyResource;
			LegacyResource.LegacySerialize(Ar);

			FMaterialShaderMapId LegacyId;
			LegacyId.Serialize(Ar, bLoadedByCookedMaterial);

			StaticParametersRuntime.StaticSwitchParameters = LegacyId.GetStaticSwitchParameters();
			TrimToOverriddenOnly(StaticParametersRuntime.StaticSwitchParameters);

			if (FStaticParameterSetEditorOnlyData* EditorOnlyStaticParameters = UE::Materials::GetMaterialEditorOnlyDataHost().GetMaterialInstanceStaticParameters(*this))
			{
				EditorOnlyStaticParameters->StaticComponentMaskParameters = LegacyId.GetStaticComponentMaskParameters();
				EditorOnlyStaticParameters->TerrainLayerWeightParameters = LegacyId.GetTerrainLayerWeightParameters();
				TrimToOverriddenOnly(EditorOnlyStaticParameters->StaticComponentMaskParameters);
			}
		}
#endif // WITH_EDITOR
	}

	if (Ar.UEVer() >= VER_UE4_MATERIAL_INSTANCE_BASE_PROPERTY_OVERRIDES)
	{
#if WITH_EDITORONLY_DATA
		if (Ar.UEVer() < VER_UE4_FIX_MATERIAL_PROPERTY_OVERRIDE_SERIALIZE)
		{
			// awful old native serialize of FMaterialInstanceBasePropertyOverrides UStruct
			bool bUnusedOverrideBaseProperties = false;
			Ar << bUnusedOverrideBaseProperties;
			bool bHasPropertyOverrides = false;
			Ar << bHasPropertyOverrides;
			if (bHasPropertyOverrides)
			{
				FArchive_Serialize_BitfieldBool(Ar, BasePropertyOverrides.bOverride_OpacityMaskClipValue);
				Ar << BasePropertyOverrides.OpacityMaskClipValue;

				if (Ar.UEVer() >= VER_UE4_MATERIAL_INSTANCE_BASE_PROPERTY_OVERRIDES_PHASE_2)
				{
					FArchive_Serialize_BitfieldBool(Ar, BasePropertyOverrides.bOverride_BlendMode);
					Ar << BasePropertyOverrides.BlendMode;
					FArchive_Serialize_BitfieldBool(Ar, BasePropertyOverrides.bOverride_ShadingModel);
					Ar << BasePropertyOverrides.ShadingModel;
					FArchive_Serialize_BitfieldBool(Ar, BasePropertyOverrides.bOverride_TwoSided);
					FArchive_Serialize_BitfieldBool(Ar, BasePropertyOverrides.TwoSided);

					if (Ar.CustomVer(FUE5MainStreamObjectVersion::GUID) >= FUE5MainStreamObjectVersion::MaterialInstanceBasePropertyOverridesThinSurface)
					{
						FArchive_Serialize_BitfieldBool(Ar, BasePropertyOverrides.bOverride_bIsThinSurface);
						FArchive_Serialize_BitfieldBool(Ar, BasePropertyOverrides.bIsThinSurface);
					}
					if (Ar.UEVer() >= VER_UE4_MATERIAL_INSTANCE_BASE_PROPERTY_OVERRIDES_DITHERED_LOD_TRANSITION)
					{
						FArchive_Serialize_BitfieldBool(Ar, BasePropertyOverrides.bOverride_DitheredLODTransition);
						FArchive_Serialize_BitfieldBool(Ar, BasePropertyOverrides.DitheredLODTransition);
					}
					// unrelated but closest change to bug
					if (Ar.UEVer() < VER_UE4_STATIC_SHADOW_DEPTH_MAPS)
					{
						// switched enum order
						switch (BasePropertyOverrides.ShadingModel)
						{
							case MSM_Unlit: BasePropertyOverrides.ShadingModel = MSM_DefaultLit; break;
							case MSM_DefaultLit: BasePropertyOverrides.ShadingModel = MSM_Unlit; break;
						}
					}
				}
			}
		}
#endif
	}
#if WITH_EDITOR
	if (Ar.IsSaving() && Ar.IsCooking() && Ar.IsPersistent() && !Ar.IsObjectReferenceCollector() && UE::ShaderLibrary::GetShaderLibraryCookHost().NeedsShaderStableKeys(EShaderPlatform::SP_NumPlatforms))
	{
		SaveShaderStableKeys(Ar.CookingTarget());
	}
#endif

	if (Ar.IsSaving() && Ar.IsCooking())
	{
		ValidateTextureOverrides(GMaxRHIShaderPlatform);
	}

#if WITH_EDITOR
	// Undo textures removal for Multi Platform Cook
	if (Ar.IsSaving() && Ar.IsCooking() && ShouldStripUnusedDefaultTextures())
	{
		ReferencedDefaultTextures.Empty();
	}
#endif

	GetPartial<FMaterialInterfaceExtension>().SerializeLegacyExtensionData(Ar);

	if (Ar.IsLoading() && Ar.CustomVer(FFortniteMainBranchObjectVersion::GUID) < FFortniteMainBranchObjectVersion::NaniteAssemblyMaterialUsage &&
		NaniteAssembliesSupported() && CVarMaterialAutoEnableNaniteAssemblyUsage.GetValueOnAnyThread())
	{
		const uint32 Nanite = 1u << MATUSAGE_Nanite;
		const uint32 NaniteAssemblies = 1u << MATUSAGE_NaniteAssemblies;

		// Only enable Nanite Assemblies if Nanite was overriden to enabled
		const bool bNaniteOverrideEnabled =
			(BasePropertyOverrides.bOverride_UsageFlags & Nanite) != 0 &&
			(BasePropertyOverrides.UsageFlags & Nanite) != 0;
		if (bNaniteOverrideEnabled)
		{
			BasePropertyOverrides.bOverride_UsageFlags |= NaniteAssemblies;
			BasePropertyOverrides.UsageFlags |= NaniteAssemblies;
		}
	}
}

void UMaterialInstance::PostDuplicate(bool bDuplicateForPIE)
{
	Super::PostDuplicate(bDuplicateForPIE);

#if WITH_EDITOR
	ValidateStaticPermutationAllowed();
#endif
}

void UMaterialInstance::PostLoad()
{
	LLM_SCOPE(ELLMTag::MaterialInstance);
	SCOPED_LOADTIMER(MaterialInstancePostLoad);
	TRACE_CPUPROFILER_EVENT_SCOPE(UMaterialInstance::PostLoad);

#if WITH_EDITORONLY_DATA // fixup serialization before everything else
	FStaticParameterSetEditorOnlyData* EditorOnlyStaticParameters = UE::Materials::GetMaterialEditorOnlyDataHost().GetMaterialInstanceStaticParameters(*this);
	if (EditorOnlyStaticParameters && !EditorOnlyStaticParameters->StaticSwitchParameters_DEPRECATED.IsEmpty())
	{
		ensure(StaticParametersRuntime.StaticSwitchParameters.IsEmpty());
		StaticParametersRuntime.StaticSwitchParameters = MoveTemp(EditorOnlyStaticParameters->StaticSwitchParameters_DEPRECATED);
	}
#endif

	Super::PostLoad();

#if WITH_EDITOR
	//recalculate any scalar params based on a curve position in an atlas in case the atlas changed
	UE::MaterialInstance::UpdateAtlasPositionScalars(ScalarParameterValues);
#endif // WITH_EDITOR

	if (FApp::CanEverRender())
	{
		// Resources can be processed / registered now that we're back on the main thread
		ProcessSerializedInlineShaderMaps(this, LoadedMaterialResources, StaticPermutationMaterialResources);
	}
	else
	{
		// Discard all loaded material resources
		for (FMaterialResource& LoadedResource : LoadedMaterialResources)
		{
			LoadedResource.DiscardShaderMap();
		}
	}
	// Empty the list of loaded resources, we don't need it anymore
	LoadedMaterialResources.Empty();

	NaniteOverrideMaterial.FixupLegacySoftReference(this);

	AssertDefaultMaterialsPostLoaded();

	// Ensure that the instance's parent is PostLoaded before the instance.
	if (Parent)
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(UMaterialInstance::PostLoad_ParentPostLoad);
		Parent->ConditionalPostLoad();
	}

#if WITH_EDITOR
	// Before anything below reads the static parameters or layer stack. The parent has enforced its own, so its stack is the one this instance renders with.
	EnforceFinal();
	ValidateStaticPermutationAllowed();
#endif

	// Add references to the expression object if we do not have one already, and fix up any names that were changed.
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(UMaterialInstance::UpdateParameters);
		UpdateParameters();
	}

	// We have to make sure the resources are created for all used textures.
	for (int32 ValueIndex = 0; ValueIndex < TextureParameterValues.Num(); ValueIndex++)
	{
		// Make sure the texture is postloaded so the resource isn't null.
		UTexture* Texture = TextureParameterValues[ValueIndex].ParameterValue;
		if (Texture)
		{
			Texture->ConditionalPostLoad();
		}
	}

	// Do the same for texture collections, parameter collections, RVT, SVT, material cache fields, toon profiles and fonts
	auto PostLoadParameterValues = [](const auto& ParameterValues)
	{
		for (const auto& Parameter : ParameterValues)
		{
			if (Parameter.ParameterValue)
			{
				Parameter.ParameterValue->ConditionalPostLoad();
			}
		}
	};
	PostLoadParameterValues(TextureCollectionParameterValues);
	PostLoadParameterValues(ParameterCollectionParameterValues);
	PostLoadParameterValues(RuntimeVirtualTextureParameterValues);
	PostLoadParameterValues(SparseVolumeTextureParameterValues);
	PostLoadParameterValues(MaterialCacheFieldParameterValues);
	PostLoadParameterValues(ToonProfileParameterValues);
	for (const FFontParameterValue& Parameter : FontParameterValues)
	{
		if (Parameter.FontValue)
		{
			Parameter.FontValue->ConditionalPostLoad();
		}
	}

	// And any material layers parameter's functions
	if (StaticParametersRuntime.bHasMaterialLayers)
	{
		for (UMaterialFunctionInterface* Dependency : StaticParametersRuntime.MaterialLayers.Layers)
		{
			if (Dependency)
			{
				Dependency->ConditionalPostLoad();
			}
		}

		for (UMaterialFunctionInterface* Dependency : StaticParametersRuntime.MaterialLayers.Blends)
		{
			if (Dependency)
			{
				Dependency->ConditionalPostLoad();
			}
		}
	}

	// And the entries of its material layer palette
	StaticParametersRuntime.MaterialLayerPalette.ConditionalPostLoadEntries();

#if WITH_EDITOR
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(UMaterialInstance::UpdateCachedData);
		UpdateCachedData();
	}
#endif

	for (UObject* Texture : ReferencedDefaultTextures)
	{
		if (Texture)
		{
			Texture->ConditionalPostLoad();
		}
	}

#if !WITH_EDITOR
	// Filter out ShadingModels field to a current platform settings
	FilterOutPlatformShadingModels(GMaxRHIShaderPlatform, ShadingModels);
#endif

	// Serialized/duplicated instances bypass the lazily-creating setters: materialize here or the overrides never reach the render thread.
	// InitStaticPermutation below reaches the wiring InitResources via CacheResourceShadersForRendering when this process can render.
	if (!GetInstanceRenderProxy() && Parent && !IsRenderRedundant())
	{
		if (InitializeRenderProxy(ERenderProxyInitMode::Deferred))
		{
			// Anything that already baked this instance's fallback must re-resolve, as at every other materialization site.
			FlushFallbackProxyDependents();
		}
	}

	// called before we cache the uniform expression as a call to SubsurfaceProfileRT/SpecularProfileRT affects the data in there
	PropagateDataToMaterialProxy();

	STAT(double MaterialLoadTime = 0);
	{
		SCOPE_SECONDS_COUNTER(MaterialLoadTime);

		const bool bSkipCompilationOnPostLoad = !UE::Materials::GetMaterialBuildHost().IsMaterialMapDDCEnabled();

		// Make sure static parameters are up to date and shaders are cached for the current platform. Without the cancellation
		// InitStaticPermutation starts with, which looks at every pending cache: an instance derived from this one post-loads it
		// first, so none has a cache pending yet.
		if (bSkipCompilationOnPostLoad)
		{
#if WITH_EDITOR
			const bool bAllowPendingActive = UE::Materials::GetMaterialBuildHost().AsyncCache_EnterAllowPendingScope();
			ON_SCOPE_EXIT
			{
				UE::Materials::GetMaterialBuildHost().AsyncCache_LeaveAllowPendingScope(bAllowPendingActive);
			};
#endif
			InitStaticPermutationInternal(EMaterialShaderPrecompileMode::None);
		}
		else
		{
			InitStaticPermutationInternal(EMaterialShaderPrecompileMode::Default);
		}
	}

	INC_FLOAT_STAT_BY(STAT_ShaderCompiling_MaterialLoading, (float)MaterialLoadTime);

#if WITH_RUNTIME_FEATURE_LEVEL_SWITCH
	FinalizeRuntimeFeatureLevelSwitchInlineShaderMaps(StaticPermutationMaterialResources);
#endif

	// Fixup for legacy instances which didn't recreate the lighting guid properly on duplication
	if (GetLinker() && GetLinker()->UEVer() < VER_UE4_BUMPED_MATERIAL_EXPORT_GUIDS)
	{
		extern TMap<FGuid, UMaterialInterface*> LightingGuidFixupMap;
		UMaterialInterface** ExistingMaterial = LightingGuidFixupMap.Find(GetLightingGuid());

		if (ExistingMaterial)
		{
			SetLightingGuid();
		}

		LightingGuidFixupMap.Add(GetLightingGuid(), this);
	}

#if WITH_EDITOR
	// A shader map still being cached (by this instance or its parent) is not available yet, the tracker updates the derived data once it is.
	if (UE::Materials::GetMaterialBuildHost().AsyncCache_DeferShaderMapDerivedData(*this, nullptr))
	{
		return;
	}
#endif

	UpdateShaderMapDerivedData();
}
void UMaterialInstance::UpdateShaderMapDerivedData()
{
	TRACE_CPUPROFILER_EVENT_SCOPE(UMaterialInstance::UpdateShaderMapDerivedData);

	if (GIsEditor && !IsTemplate() && Parent)
	{
		// Ensure that the ReferencedTextureGuids array is up to date.
		UpdateLightmassTextureTracking();
	}

	UE::Materials::GetMaterialHost().PrecachePostLoadPSOs(*this);
	//DumpDebugInfo(*GLog);

	CacheTexturesSamplingInfo();
}

UMaterialInstance const* UMaterialInstance::FindFinalInstance() const
{
	// Bounded walk, a corrupt parent chain can loop
	TArray<UMaterialInstance const*, TInlineAllocator<8>> Visited;
	for (UMaterialInstance const* Instance = this; Instance && !Visited.Contains(Instance); Instance = Cast<UMaterialInstance>(Instance->Parent))
	{
		if (Instance->bFinal)
		{
			return Instance;
		}
		Visited.Add(Instance);
	}
	return nullptr;
}

bool UMaterialInstance::IsFinalOrHasFinalAncestor() const
{
	return FindFinalInstance() != nullptr;
}

UMaterialInstance const* UMaterialInstance::FindFinalAncestor() const
{
	UMaterialInstance const* ParentInstance = Cast<UMaterialInstance>(Parent);
	return ParentInstance ? ParentInstance->FindFinalInstance() : nullptr;
}

UMaterialInstance const* UMaterialInstance::GetStaticParameterSource() const
{
	// A final instance below another final is suppressed too, so the outermost final applies. Bounded, a corrupt parent chain can loop.
	TArray<UMaterialInstance const*, TInlineAllocator<8>> Visited;
	UMaterialInstance const* Source = this;
	while (UMaterialInstance const* FinalAncestor = Source->FindFinalAncestor())
	{
		if (Visited.Contains(FinalAncestor))
		{
			break;
		}
		Visited.Add(FinalAncestor);
		Source = FinalAncestor;
	}
	return Source;
}



#if WITH_EDITOR
bool UMaterialInstance::HasStaticPermutationOverrides() const
{
	// Read from the authored flags, not the cached properties, so it holds before InitStaticPermutation has run
	return HasStaticParameters() || BasePropertyOverrides.HasPermutingOverrides();
}

bool UMaterialInstance::HasStashedStaticPermutationOverrides() const
{
	return GetPartial<FMaterialInterfaceExtension>().HasStashedStaticPermutationOverrides();
}

bool UMaterialInstance::EnforceFinal()
{
	return GetPartial<FMaterialInterfaceExtension>().EnforceFinal();
}

bool UMaterialInstance::CanBeFinal() const
{
	FMaterialCachedExpressionData const& ExpressionData = GetCachedExpressionData();
	return !ExpressionData.EditorOnlyData || ExpressionData.EditorOnlyData->LandscapeLayerNames.IsEmpty();
}

bool UMaterialInstance::CanEditChange(const FProperty* InProperty) const
{
	if (!Super::CanEditChange(InProperty))
	{
		return false;
	}
	return UE::Materials::GetMaterialBuildHost().MaterialInstance_CanEditChange(*this, InProperty);
}

void UMaterialInstance::GetAssetRegistryTags(FAssetRegistryTagsContext Context) const
{
	Super::GetAssetRegistryTags(Context);

	// Emitted only when true, a missing tag means false, so ordinary material instances carry no extra tag
	if (bFinal)
	{
		Context.AddTag(FAssetRegistryTag(GET_MEMBER_NAME_CHECKED(UMaterialInstance, bFinal), TEXT("True"), FAssetRegistryTag::TT_Alphabetical));
	}

	// Always emitted, so a missing tag means the asset was saved before the tag existed. Describes this asset alone, overrides
	// stashed for a final ancestor count, they are still authored on it.
	const bool bHasOverrides = HasStaticPermutationOverrides() || HasStashedStaticPermutationOverrides();
	Context.AddTag(FAssetRegistryTag("HasStaticPermutationOverrides", bHasOverrides ? TEXT("True") : TEXT("False"), FAssetRegistryTag::TT_Alphabetical));
}

EDataValidationResult UMaterialInstance::IsDataValid(FDataValidationContext& Context) const
{
	EDataValidationResult Result = Super::IsDataValid(Context);
	if (GetPartial<FMaterialInterfaceExtension>().IsBuildDataValid(Context) == EDataValidationResult::Invalid)
	{
		Result = EDataValidationResult::Invalid;
	}
	return Result;
}

void UMaterialInstance::ValidateStaticPermutationAllowed()
{
	GetPartial<FMaterialInterfaceExtension>().ValidateStaticPermutationAllowed();
}
#endif // WITH_EDITOR

#if WITH_EDITORONLY_DATA
void UMaterialInstance::DeclareConstructClasses(TArray<FTopLevelAssetPath>& OutConstructClasses, const UClass* SpecificSubclass)
{
	Super::DeclareConstructClasses(OutConstructClasses, SpecificSubclass);
	if (const UClass* EditorOnlyDataClass = UE::Materials::GetMaterialEditorOnlyDataHost().GetEditorOnlyDataClass(*GetDefault<UMaterialInstance>()))
	{
		OutConstructClasses.Add(FTopLevelAssetPath(EditorOnlyDataClass));
	}
}
#endif

void UMaterialInstance::BeginDestroy()
{
#if WITH_ODSC
	UE::Materials::GetMaterialHost().UnregisterODSCMaterialInstance(this);
#endif

	// RF_BeginDestroyed is already set, so a materialization locking after this snapshot gives up and one locking before published the proxy read
	// here. Destruction is garbage collection, never a transaction, so the scene notify below may take the plain scene lock.
	FMaterialInstanceRenderProxy* LocalRenderProxy = nullptr;
	bool bPurgeComponentDependents = false;
	bool bPurgeSceneDependents = false;
	{
		UE::TUniqueLock Lock(RenderProxyMutex);
		LocalRenderProxy = RenderProxy;
		bPurgeComponentDependents = bProvidedFallbackRenderProxy;
		bPurgeSceneDependents = bRegisteredSceneFallbackDependency;
	}

	// Purge fallback bookkeeping so never-materialized instances do not leak dependent entries; the flags gate the cost so instances
	// that only ever served per-frame dynamic fetches pay nothing here.
	if (bPurgeComponentDependents)
	{
		UE::Materials::GetMaterialHost().PurgeFallbackProxyDependents(*this);
	}
	if (bPurgeSceneDependents && !IsEngineExitRequested())
	{
		const UMaterialInterface* Instances[] = { this };
		UE::Materials::GetMaterialHost().NotifyMaterialFallbackProxiesMaterialized(Instances, /*bInvalidateDependents*/ false);
	}

	TArray<TRefCountPtr<FMaterialResource>> ResourcesToDestroy;
	for (FMaterialResource* CurrentResource : StaticPermutationMaterialResources)
	{
		CurrentResource->SetOwnerBeginDestroyed();
		if (CurrentResource->PrepareDestroy_GameThread())
		{
			ResourcesToDestroy.Add(CurrentResource);
		}
	}

	Super::BeginDestroy();

	if (LocalRenderProxy || ResourcesToDestroy.Num() > 0)
	{
		ENQUEUE_RENDER_COMMAND(BeginDestroyCommand)(
		[ResourcesToDestroy = MoveTemp(ResourcesToDestroy), LocalRenderProxy, this](FRHICommandListImmediate& RHICmdList) mutable
		{
			if (LocalRenderProxy)
			{
				LocalRenderProxy->MarkForGarbageCollection();
				LocalRenderProxy->ReleaseResource();
			}

			for (FMaterialResource* CurrentResource : ResourcesToDestroy)
			{
				CurrentResource->PrepareDestroy_RenderThread();
			}

			// Clear all references before clearing the flags below.
			ResourcesToDestroy.Empty();

			// And remove from deferred uniform expression cache queue if it's in that
			if (bCachingUniformExpressions)
			{
				if (LocalRenderProxy)
				{
					LocalRenderProxy->CancelCacheUniformExpressions();
				}
				bCachingUniformExpressions = false;
			}
		});
	}
}

bool UMaterialInstance::IsReadyForFinishDestroy()
{
	bool bIsReady = Super::IsReadyForFinishDestroy();

	// Garbage collection polls this only after every unreachable object ran BeginDestroy, so the clear lands behind the BeginDestroy commands of the
	// child instances whose proxies may still resolve their parent chain through RenderThreadRenderProxy.
	if (bResourceCreated && !bRenderThreadRenderProxyReleaseQueued)
	{
		bRenderThreadRenderProxyReleaseQueued = true;
		ENQUEUE_RENDER_COMMAND(ReleaseMaterialInstanceRenderThreadProxy)([this](FRHICommandListImmediate&)
		{
			RenderThreadRenderProxy = nullptr;
			bResourceCreated = false;
		});
	}

	return bIsReady && !bResourceCreated;
}

void UMaterialInstance::FinishDestroy()
{
	if(!HasAnyFlags(RF_ClassDefaultObject))
	{
		FMaterialInstanceRenderProxy* LocalRenderProxy = nullptr;
		{
			UE::TUniqueLock Lock(RenderProxyMutex);
			LocalRenderProxy = RenderProxy;
			RenderProxy = nullptr;
		}
		if (LocalRenderProxy)
		{
			LocalRenderProxy->GameThread_Destroy();
		}
	}

	for (FMaterialResource* CurrentResource : StaticPermutationMaterialResources)
	{
		delete CurrentResource;
	}
	StaticPermutationMaterialResources.Empty();
#if WITH_EDITOR
	if (!GExitPurge)
	{
		ClearAllCachedCookedPlatformData();
	}
#endif
	CachedData.Reset();

	Super::FinishDestroy();
}

void UMaterialInstance::AddReferencedObjects(UObject* InThis, FReferenceCollector& Collector)
{
	UMaterialInstance* This = CastChecked<UMaterialInstance>(InThis);

#if WITH_EDITORONLY_DATA
	if (This->ParentBeforeEdit.IsSet())
	{
		Collector.AddReferencedObject(This->ParentBeforeEdit.GetValue(), This);
	}
#endif

	if (This->bHasStaticPermutationResource)
	{
		for (FMaterialResource* CurrentResource : This->StaticPermutationMaterialResources)
		{
			CurrentResource->AddReferencedObjects(Collector);
		}
	}

	Super::AddReferencedObjects(This, Collector);
}


bool UMaterialInstance::SetParentInternal(UMaterialInterface* NewParent, bool RecacheShaders)
{
	bool bSetParent = false;
	bool bEnforcedFinal = false;
#if WITH_EDITOR
	// Loaded descendants are refreshed when the final ancestors above them change
	UMaterialInstance const* const FinalAncestorBefore = FindFinalAncestor();
	UMaterialInstance const* const StaticParameterSourceBefore = GetStaticParameterSource();
#endif
	if (!Parent || Parent != NewParent)
	{
		// Check if the new parent is already an existing child
		UMaterialInstance* ParentAsMaterialInstance = Cast<UMaterialInstance>(NewParent);

		if (ParentAsMaterialInstance != nullptr && ParentAsMaterialInstance->IsChildOf(this))
		{
			UE_LOGF(LogMaterial, Warning, "%ls is not a valid parent for %ls as it is already a child of this material instance.",
				   *ParentAsMaterialInstance->GetFullName(),
				   *GetFullName());
		}
		else if (NewParent &&
				 !NewParent->IsA(UMaterial::StaticClass()) &&
				 !NewParent->IsA(UMaterialInstanceConstant::StaticClass()))
		{
			UE_LOGF(LogMaterial, Warning, "%ls is not a valid parent for %ls. Only Materials and MaterialInstanceConstants are valid parents for a material instance. Outer is %ls",
				*NewParent->GetFullName(),
				*GetFullName(),
				*GetNameSafe(GetOuter()));
		}
		else
		{
#if WITH_EDITOR
			// Reparenting changes inherited inputs even when shader recaching is deferred, including those of descendants.
			UE::Materials::GetMaterialBuildHost().AsyncCache_CancelForEdit(*this);
#endif
			Parent = NewParent;
			bSetParent = true;

#if WITH_EDITOR
			// Important to notify when the parent change for Material -> Material relationship update
			GetPartial<FMaterialInterfaceExtension>().OnEditorMaterialChanged();
#endif

			if( Parent )
			{
				// It is possible to set a material's parent while post-loading. In
				// such a case it is also possible that the parent has not been
				// post-loaded, so call ConditionalPostLoad() just in case.
				Parent->ConditionalPostLoad();
			}

#if WITH_EDITOR
			// The new chain can add or remove a final ancestor
			if (IsInGameThread())
			{
				bEnforcedFinal = EnforceFinal();
			}
#endif
		}

		// A parent change invalidates the redundancy the elision was decided on: materialize before the wiring below so InitResources runs once with the proxy in place.
		// IsRenderRedundant reads game-thread profile state, so off the game thread materialize conservatively.
		bool bMaterializedForNewParent = false;
		if (bSetParent && !GetInstanceRenderProxy() && Parent && (!IsInGameThread() || !IsRenderRedundant()))
		{
			bMaterializedForNewParent = InitializeRenderProxy(ERenderProxyInitMode::Deferred);
			if (bMaterializedForNewParent && !IsInGameThread())
			{
				// The wiring below is game-thread work: the frame-start drain repeats it with the proxy in place and flushes the dependents.
				UE::MaterialInstance::Private::QueueDeferredRenderProxyInitialization(*this);
			}
		}
		if (bSetParent)
		{
			// The parameter arrays were last verified against the previous parent.
			bPendingFullRedundancyCheck = true;
		}

		// Overrides stashed or put back change whether the instance has a permutation, whatever the caller asked for
		if (bSetParent && (RecacheShaders || bEnforcedFinal))
		{
			// delete all the existing resources that may have previous parent as the owner
			if (StaticPermutationMaterialResources.Num() > 0)
			{
				FMaterialResourceDeferredDeletionArray ResourcesToFree;
				ResourcesToFree = MoveTemp(StaticPermutationMaterialResources);
				FMaterial::DeferredDeleteArray(ResourcesToFree);
				StaticPermutationMaterialResources.Reset();
			}
			InitStaticPermutation();
		}
		else
		{
			InitResources();
		}

		if (bSetParent)
		{
			if (bMaterializedForNewParent)
			{
				// Off the game thread the queued initialization flushes.
				if (IsInGameThread())
				{
					FlushFallbackProxyDependents();
				}
			}
			else
			{
				// A still proxy-less reparent leaves primitives holding the old parent chain's proxy: refresh the cached fallback draws.
				bool bRefreshFallbackDependents = false;
				{
					UE::TUniqueLock Lock(RenderProxyMutex);
					bRefreshFallbackDependents = !RenderProxy && bProvidedFallbackRenderProxy;
				}
				if (bRefreshFallbackDependents)
				{
					if (IsInGameThread())
					{
						FlushFallbackProxyDependents();
					}
					else
					{
						UE::MaterialInstance::Private::QueueDeferredFallbackDependentFlush(*this);
					}
				}
			}
		}
	}

	if (bSetParent)
	{
		OnBaseMaterialSetEvent.Broadcast(this);
	}

#if WITH_EDITOR
	// Undo restores Parent without coming through here, PostTransacted covers it. Dynamic and transient instances are skipped, every
	// new one changes its final ancestor from null here, and none of them has descendants with static permutations to refresh.
	if (bSetParent && GIsEditor && IsInGameThread() && !IsA<UMaterialInstanceDynamic>() && GetPackage() != GetTransientPackage()
		&& (FindFinalAncestor() != FinalAncestorBefore || GetStaticParameterSource() != StaticParameterSourceBefore || FindFinalInstance() != nullptr))
	{
		GetPartial<FMaterialInterfaceExtension>().OnParentChangedEditor();
	}
#endif

	return bSetParent;
}

bool UMaterialInstance::SetVectorParameterByIndexInternal(int32 ParameterIndex, FLinearColor Value)
{
	FVectorParameterValue* ParameterValue = GameThread_FindParameterByIndex(VectorParameterValues, ParameterIndex);
	if (ParameterValue == nullptr)
	{
		return false;
	}

	if(ParameterValue->ParameterValue != Value)
	{
		ParameterValue->ParameterValue = Value;
		// Update the material instance data in the rendering thread.
		GameThread_UpdateMIParameter(this, *ParameterValue);
	}

	return true;
}


void UMaterialInstance::ReserveParameterValuesInternal(EMaterialParameterType Type, int32 Capacity)
{
	switch (Type)
	{
	case EMaterialParameterType::Scalar: ScalarParameterValues.Reserve(Capacity); break;
	case EMaterialParameterType::Vector: VectorParameterValues.Reserve(Capacity); break;
	case EMaterialParameterType::DoubleVector: DoubleVectorParameterValues.Reserve(Capacity); break;
	case EMaterialParameterType::Texture: TextureParameterValues.Reserve(Capacity); break;
	case EMaterialParameterType::TextureCollection: TextureCollectionParameterValues.Reserve(Capacity); break;
	case EMaterialParameterType::ParameterCollection: ParameterCollectionParameterValues.Reserve(Capacity); break;
	case EMaterialParameterType::Font: FontParameterValues.Reserve(Capacity); break;
	case EMaterialParameterType::RuntimeVirtualTexture: RuntimeVirtualTextureParameterValues.Reserve(Capacity); break;
	case EMaterialParameterType::SparseVolumeTexture: SparseVolumeTextureParameterValues.Reserve(Capacity); break;
	case EMaterialParameterType::ToonProfile: ToonProfileParameterValues.Reserve(Capacity); break;
	case EMaterialParameterType::MaterialCacheField: MaterialCacheFieldParameterValues.Reserve(Capacity); break;
	default: checkNoEntry();
	}
}

void UMaterialInstance::AddParameterValueInternal(const FMaterialParameterInfo& ParameterInfo, const FMaterialParameterMetadata& Meta, EMaterialSetParameterValueFlags Flags)
{
	const bool bUseAtlas = EnumHasAnyFlags(Flags, EMaterialSetParameterValueFlags::SetCurveAtlas);
	const FMaterialParameterValue& Value = Meta.Value;
	FScalarParameterAtlasInstanceData AtlasData;
	switch (Value.Type)
	{
	case EMaterialParameterType::Scalar:
#if WITH_EDITORONLY_DATA
		if (bUseAtlas)
		{
			AtlasData.bIsUsedAsAtlasPosition = Meta.bUsedAsAtlasPosition;
			AtlasData.Atlas = Meta.ScalarAtlas;
			AtlasData.Curve = Meta.ScalarCurve;
		}
#endif // WITH_EDITORONLY_DATA
		ScalarParameterValues.Emplace(ParameterInfo, Value.AsScalar(), AtlasData);
		break;
	case EMaterialParameterType::Vector: VectorParameterValues.Emplace(ParameterInfo, Value.AsLinearColor()); break;
	case EMaterialParameterType::DoubleVector: DoubleVectorParameterValues.Emplace(ParameterInfo, Value.AsVector4d()); break;
	case EMaterialParameterType::Texture: TextureParameterValues.Emplace(ParameterInfo, Value.Texture); break;
	case EMaterialParameterType::TextureCollection: TextureCollectionParameterValues.Emplace(ParameterInfo, Value.TextureCollection); break;
	case EMaterialParameterType::ParameterCollection: ParameterCollectionParameterValues.Emplace(ParameterInfo, Value.ParameterCollection); break;
	case EMaterialParameterType::Font: FontParameterValues.Emplace(ParameterInfo, Value.Font.Value, Value.Font.Page); break;
	case EMaterialParameterType::RuntimeVirtualTexture: RuntimeVirtualTextureParameterValues.Emplace(ParameterInfo, Value.RuntimeVirtualTexture); break;
	case EMaterialParameterType::SparseVolumeTexture: SparseVolumeTextureParameterValues.Emplace(ParameterInfo, Value.SparseVolumeTexture); break;
	case EMaterialParameterType::ToonProfile: ToonProfileParameterValues.Emplace(ParameterInfo, Value.ToonProfile); break;
	case EMaterialParameterType::MaterialCacheField: MaterialCacheFieldParameterValues.Emplace(ParameterInfo, Value.MaterialCacheField); break;
	case EMaterialParameterType::StaticSwitch: break;
	default: checkNoEntry();
	}
}

void UMaterialInstance::SetParameterValueInternal(const FMaterialParameterInfo& ParameterInfo, const FMaterialParameterMetadata& Meta, EMaterialSetParameterValueFlags Flags)
{
	const bool bUseAtlas = EnumHasAnyFlags(Flags, EMaterialSetParameterValueFlags::SetCurveAtlas);
	const FMaterialParameterValue& Value = Meta.Value;
	FScalarParameterAtlasInstanceData AtlasData;
	switch (Value.Type)
	{
	case EMaterialParameterType::Scalar:
#if WITH_EDITORONLY_DATA
		if (bUseAtlas)
		{
			AtlasData.bIsUsedAsAtlasPosition = Meta.bUsedAsAtlasPosition;
			AtlasData.Atlas = Meta.ScalarAtlas;
			AtlasData.Curve = Meta.ScalarCurve;
		}
#endif // WITH_EDITORONLY_DATA
		SetScalarParameterValueInternal(ParameterInfo, Value.AsScalar(), bUseAtlas, AtlasData);
		break;
	case EMaterialParameterType::Vector: SetVectorParameterValueInternal(ParameterInfo, Value.AsLinearColor()); break;
	case EMaterialParameterType::DoubleVector: SetDoubleVectorParameterValueInternal(ParameterInfo, Value.AsVector4d()); break;
	case EMaterialParameterType::Texture: SetTextureParameterValueInternal(ParameterInfo, Value.Texture); break;
	case EMaterialParameterType::TextureCollection: SetTextureCollectionParameterValueInternal(ParameterInfo, Value.TextureCollection); break;
	case EMaterialParameterType::Font: SetFontParameterValueInternal(ParameterInfo, Value.Font.Value, Value.Font.Page); break;
	case EMaterialParameterType::RuntimeVirtualTexture: SetRuntimeVirtualTextureParameterValueInternal(ParameterInfo, Value.RuntimeVirtualTexture); break;
	case EMaterialParameterType::SparseVolumeTexture: SetSparseVolumeTextureParameterValueInternal(ParameterInfo, Value.SparseVolumeTexture); break;
	case EMaterialParameterType::ToonProfile: SetToonProfileParameterValueInternal(ParameterInfo, Value.ToonProfile); break;
	case EMaterialParameterType::MaterialCacheField: SetMaterialCacheFieldParameterValueInternal(ParameterInfo, Value.MaterialCacheField); break;
	case EMaterialParameterType::ParameterCollection: SetParameterCollectionParameterValueInternal(ParameterInfo, Value.ParameterCollection); break;
	default: checkNoEntry();
	}
}

void UMaterialInstance::SetTextureCollectionParameterValueInternal(const FMaterialParameterInfo& ParameterInfo, UTextureCollection* Value)
{
	LLM_SCOPE(ELLMTag::MaterialInstance);

	if (Value)
	{
		Value->ConditionalPostLoad();
	}

	FTextureCollectionParameterValue* ParameterValue = GameThread_FindParameterByName(TextureCollectionParameterValues, ParameterInfo);

	bool bForceUpdate = false;
	if (!ParameterValue)
	{
		// If there's no element for the named parameter in array yet, add one.
		ParameterValue = new(TextureCollectionParameterValues) FTextureCollectionParameterValue;
		ParameterValue->ParameterInfo = ParameterInfo;
		ParameterValue->ExpressionGUID.Invalidate();
		bForceUpdate = true;
	}

	// Don't enqueue an update if it isn't needed
	if (bForceUpdate || ParameterValue->ParameterValue != Value)
	{
		// set as an ensure, because it is somehow possible to accidentally pass non-textures into here via blueprints...
		if (Value && ensureMsgf(Value->IsA(UTextureCollection::StaticClass()), TEXT("Expecting a UTextureCollection! Value='%s' class='%s'"), *Value->GetName(), *Value->GetClass()->GetName()))
		{
			ParameterValue->ParameterValue = Value;
			Value->AddToCluster(this, true);
			// Update the material instance data in the rendering thread.
			GameThread_UpdateMIParameter(this, *ParameterValue);

			// The textures of the collection are part of the streaming-texture sampling cache,
			// so it must be rebuilt for the new collection.
			CacheTexturesSamplingInfo();

#if WITH_EDITOR
			GetPartial<FMaterialInterfaceExtension>().OnEditorMaterialChanged();
#endif
		}
	}
}

void UMaterialInstance::SetParameterCollectionParameterValueInternal(const FMaterialParameterInfo& ParameterInfo, UMaterialParameterCollection* Value)
{
	LLM_SCOPE(ELLMTag::MaterialInstance);

	if (Value)
	{
		Value->ConditionalPostLoad();
	}

	FParameterCollectionParameterValue* ParameterValue = GameThread_FindParameterByName(ParameterCollectionParameterValues, ParameterInfo);

	bool bForceUpdate = false;
	if (!ParameterValue)
	{
		// If there's no element for the named parameter in array yet, add one.
		ParameterValue = new(ParameterCollectionParameterValues) FParameterCollectionParameterValue;
		ParameterValue->ParameterInfo = ParameterInfo;
		ParameterValue->ExpressionGUID.Invalidate();
		bForceUpdate = true;
	}

	// Don't enqueue an update if it isn't needed
	if (bForceUpdate || ParameterValue->ParameterValue != Value)
	{
		// set as an ensure, because it is somehow possible to accidentally pass non-parameters into here via blueprints...
		if (Value && ensureMsgf(Value->IsA(UMaterialParameterCollection::StaticClass()), TEXT("Expecting a UMaterialParameterCollection! Value='%s' class='%s'"), *Value->GetName(), *Value->GetClass()->GetName()))
		{
			ParameterValue->ParameterValue = Value;
			Value->AddToCluster(this, true);
			// Update the material instance data in the rendering thread.
			GameThread_UpdateMIParameter(this, *ParameterValue);

#if WITH_EDITOR
			GetPartial<FMaterialInterfaceExtension>().OnEditorMaterialChanged();
#endif
		}
	}
}

void UMaterialInstance::SetRuntimeVirtualTextureParameterValueInternal(const FMaterialParameterInfo& ParameterInfo, URuntimeVirtualTexture* Value)
{
	LLM_SCOPE(ELLMTag::MaterialInstance);

	if (Value)
	{
		Value->ConditionalPostLoad();
	}

	FRuntimeVirtualTextureParameterValue* ParameterValue = GameThread_FindParameterByName(RuntimeVirtualTextureParameterValues, ParameterInfo);

	bool bForceUpdate = false;
	if (!ParameterValue)
	{
		// If there's no element for the named parameter in array yet, add one.
		ParameterValue = new(RuntimeVirtualTextureParameterValues) FRuntimeVirtualTextureParameterValue;
		ParameterValue->ParameterInfo = ParameterInfo;
		ParameterValue->ExpressionGUID.Invalidate();
		bForceUpdate = true;
	}

	// Don't enqueue an update if it isn't needed
	if (bForceUpdate || ParameterValue->ParameterValue != Value)
	{
		// set as an ensure, because it is somehow possible to accidentally pass non-textures into here via blueprints...
		if (Value && ensureMsgf(Value->IsA(URuntimeVirtualTexture::StaticClass()), TEXT("Expecting a URuntimeVirtualTexture! Value='%s' class='%s'"), *Value->GetName(), *Value->GetClass()->GetName()))
		{
			ParameterValue->ParameterValue = Value;
			Value->AddToCluster(this, true);
			// Update the material instance data in the rendering thread.
			GameThread_UpdateMIParameter(this, *ParameterValue);

#if WITH_EDITOR
			GetPartial<FMaterialInterfaceExtension>().OnEditorMaterialChanged();
#endif
		}
	}
}

void UMaterialInstance::SetMaterialCacheFieldParameterValueInternal(const FMaterialParameterInfo& ParameterInfo, UMaterialCacheField* Value)
{
	LLM_SCOPE(ELLMTag::MaterialInstance);

	if (Value)
	{
		Value->ConditionalPostLoad();
	}

	FMaterialCacheFieldParameterValue* ParameterValue = GameThread_FindParameterByName(MaterialCacheFieldParameterValues, ParameterInfo);

	bool bForceUpdate = false;
	if (!ParameterValue)
	{
		// If there's no element for the named parameter in array yet, add one.
		ParameterValue = new(MaterialCacheFieldParameterValues) FMaterialCacheFieldParameterValue;
		ParameterValue->ParameterInfo = ParameterInfo;
		ParameterValue->ExpressionGUID.Invalidate();
		bForceUpdate = true;
	}

	// Don't enqueue an update if it isn't needed
	if (bForceUpdate || ParameterValue->ParameterValue != Value)
	{
		ParameterValue->ParameterValue = Value;

		// Update the material instance data in the rendering thread.
		GameThread_UpdateMIParameter(this, *ParameterValue);

#if WITH_EDITOR
		GetPartial<FMaterialInterfaceExtension>().OnEditorMaterialChanged();
#endif
	}
}

void UMaterialInstance::SetSparseVolumeTextureParameterValueInternal(const FMaterialParameterInfo& ParameterInfo, USparseVolumeTexture* Value)
{
	LLM_SCOPE(ELLMTag::MaterialInstance);

	if (Value)
	{
		Value->ConditionalPostLoad();
	}

	FSparseVolumeTextureParameterValue* ParameterValue = GameThread_FindParameterByName(SparseVolumeTextureParameterValues, ParameterInfo);

	bool bForceUpdate = false;
	if (!ParameterValue)
	{
		// If there's no element for the named parameter in array yet, add one.
		ParameterValue = new(SparseVolumeTextureParameterValues) FSparseVolumeTextureParameterValue;
		ParameterValue->ParameterInfo = ParameterInfo;
		ParameterValue->ExpressionGUID.Invalidate();
		bForceUpdate = true;
	}

	// Don't enqueue an update if it isn't needed
	if (bForceUpdate || ParameterValue->ParameterValue != Value)
	{
		// set as an ensure, because it is somehow possible to accidentally pass non-textures into here via blueprints...
		if (Value && ensureMsgf(Value->IsA(USparseVolumeTexture::StaticClass()), TEXT("Expecting a USparseVolumeTexture! Value='%s' class='%s'"), *Value->GetName(), *Value->GetClass()->GetName()))
		{
			ParameterValue->ParameterValue = Value;
			// Update the material instance data in the rendering thread.
			GameThread_UpdateMIParameter(this, *ParameterValue);

#if WITH_EDITOR
			GetPartial<FMaterialInterfaceExtension>().OnEditorMaterialChanged();
#endif
		}
	}
}

void UMaterialInstance::SetFontParameterValueInternal(const FMaterialParameterInfo& ParameterInfo, UFont* FontValue, int32 FontPage)
{
	LLM_SCOPE(ELLMTag::MaterialInstance);

	if (FontValue)
	{
		FontValue->ConditionalPostLoad();
	}

	FFontParameterValue* ParameterValue = GameThread_FindParameterByName(FontParameterValues, ParameterInfo);

	bool bForceUpdate = false;
	if (!ParameterValue)
	{
		// If there's no element for the named parameter in array yet, add one.
		ParameterValue = new(FontParameterValues) FFontParameterValue;
		ParameterValue->ParameterInfo = ParameterInfo;
		ParameterValue->ExpressionGUID.Invalidate();
		bForceUpdate = true;
	}

	// Don't enqueue an update if it isn't needed
	if (bForceUpdate ||
		ParameterValue->FontValue != FontValue ||
		ParameterValue->FontPage != FontPage)
	{
		ParameterValue->FontValue = FontValue;
		ParameterValue->FontPage = FontPage;
		if (FontValue)
		{
			FontValue->AddToCluster(this, true);
		}
		// Update the material instance data in the rendering thread.
		GameThread_UpdateMIParameter(this, *ParameterValue);
	}
}

void UMaterialInstance::SetToonProfileParameterValueInternal(const FMaterialParameterInfo& ParameterInfo, UToonProfile* Value)
{
	LLM_SCOPE(ELLMTag::MaterialInstance);

	if (Value)
	{
		Value->ConditionalPostLoad();
	}

	FToonProfileParameterValue* ParameterValue = GameThread_FindParameterByName(ToonProfileParameterValues, ParameterInfo);

	bool bForceUpdate = false;
	if (!ParameterValue)
	{
		ParameterValue = new(ToonProfileParameterValues) FToonProfileParameterValue;
		ParameterValue->ParameterInfo = ParameterInfo;
		ParameterValue->ExpressionGUID.Invalidate();
		bForceUpdate = true;
	}

	if (bForceUpdate || ParameterValue->ParameterValue != Value)
	{
		ParameterValue->ParameterValue = Value;
		if (Value)
		{
			Value->AddToCluster(this, true);
		}
		if (FMaterialInstanceRenderProxy* InstanceProxy = PrepareRenderProxyForParameterUpdate(false))
		{
			const UE::Materials::FMaterialProfileRef ProfileRef{ GetPartial<FMaterialInterfaceExtension>().GetToonProfileType(), Value };
			ENQUEUE_RENDER_COMMAND(SetMIToonProfileParameterValue)(
				[InstanceProxy, ParameterInfo, ProfileRef](FRHICommandListImmediate& RHICmdList)
				{
					InstanceProxy->RenderThread_UpdateParameter(ParameterInfo, ProfileRef);
					InstanceProxy->CacheUniformExpressions(RHICmdList, false);
				});
		}

#if WITH_EDITOR
		GetPartial<FMaterialInterfaceExtension>().OnEditorMaterialChanged();
#endif
	}
}

void UMaterialInstance::SetVectorParameterValueInternal(const FMaterialParameterInfo& ParameterInfo, FLinearColor Value)
{
	LLM_SCOPE(ELLMTag::MaterialInstance);

	FVectorParameterValue* ParameterValue = GameThread_FindParameterByName(VectorParameterValues, ParameterInfo);

	bool bForceUpdate = false;
	if(!ParameterValue)
	{
		// If there's no element for the named parameter in array yet, add one.
		ParameterValue = new(VectorParameterValues) FVectorParameterValue;
		ParameterValue->ParameterInfo = ParameterInfo;
		ParameterValue->ExpressionGUID.Invalidate();
		bForceUpdate = true;
	}

	// Don't enqueue an update if it isn't needed
	if (bForceUpdate || ParameterValue->ParameterValue != Value)
	{
		ParameterValue->ParameterValue = Value;
		// Update the material instance data in the rendering thread.
		GameThread_UpdateMIParameter(this, *ParameterValue);
	}
}

void UMaterialInstance::SetDoubleVectorParameterValueInternal(const FMaterialParameterInfo& ParameterInfo, FVector4d Value)
{
	LLM_SCOPE(ELLMTag::MaterialInstance);

	FDoubleVectorParameterValue* ParameterValue = GameThread_FindParameterByName(DoubleVectorParameterValues, ParameterInfo);

	bool bForceUpdate = false;
	if (!ParameterValue)
	{
		// If there's no element for the named parameter in array yet, add one.
		ParameterValue = new(DoubleVectorParameterValues) FDoubleVectorParameterValue;
		ParameterValue->ParameterInfo = ParameterInfo;
		ParameterValue->ExpressionGUID.Invalidate();
		bForceUpdate = true;
	}

	// Don't enqueue an update if it isn't needed
	if (bForceUpdate || ParameterValue->ParameterValue != Value)
	{
		ParameterValue->ParameterValue = Value;
		// Update the material instance data in the rendering thread.
		GameThread_UpdateMIParameter(this, *ParameterValue);
	}
}

bool UMaterialInstance::SetScalarParameterByIndexInternal(int32 ParameterIndex, float Value)
{
	FScalarParameterValue* ParameterValue = GameThread_FindParameterByIndex(ScalarParameterValues, ParameterIndex);
	if (ParameterValue == nullptr)
	{
		return false;
	}
	
	if(ParameterValue->ParameterValue != Value)
	{
		ParameterValue->ParameterValue = Value;
		// Update the material instance data in the rendering thread.
		GameThread_UpdateMIParameter(this, *ParameterValue);
	}

	return true;
}

void UMaterialInstance::SetScalarParameterValueInternal(const FMaterialParameterInfo& ParameterInfo, float Value, bool bUseAtlas, FScalarParameterAtlasInstanceData AtlasData)
{
	LLM_SCOPE(ELLMTag::MaterialInstance);

	FScalarParameterValue* ParameterValue = GameThread_FindParameterByName(ScalarParameterValues, ParameterInfo);

	bool bForceUpdate = false;
	if(!ParameterValue)
	{
		// If there's no element for the named parameter in array yet, add one.
		ParameterValue = new(ScalarParameterValues) FScalarParameterValue;
		ParameterValue->ParameterInfo = ParameterInfo;
		ParameterValue->ExpressionGUID.Invalidate();
		bForceUpdate = true;
	}

	float ValueToSet = Value;
#if WITH_EDITORONLY_DATA
	if (bUseAtlas)
	{
#if WITH_EDITOR
		UCurveLinearColorAtlas* Atlas = Cast<UCurveLinearColorAtlas>(AtlasData.Atlas.Get());
		UCurveLinearColor* Curve = Cast<UCurveLinearColor>(AtlasData.Curve.Get());
		int32 Index = INDEX_NONE;
		if (Atlas && Curve && Atlas->GetEditorCurveIndex(Curve, Index))
		{
			ValueToSet = (float)Index;
		}
#endif
		ParameterValue->AtlasData = AtlasData;
	}
#endif // WITH_EDITORONLY_DATA

	// Don't enqueue an update if it isn't needed
	if (bForceUpdate || ParameterValue->ParameterValue != ValueToSet)
	{
		ParameterValue->ParameterValue = ValueToSet;
		// Update the material instance data in the rendering thread.
		GameThread_UpdateMIParameter(this, *ParameterValue);
	}
}

void UMaterialInstance::SetTextureParameterValueInternal(const FMaterialParameterInfo& ParameterInfo, UTexture* Value)
{
	LLM_SCOPE(ELLMTag::MaterialInstance);

	if (Value)
	{
		Value->ConditionalPostLoad();
	}

	FTextureParameterValue* ParameterValue = GameThread_FindParameterByName(TextureParameterValues, ParameterInfo);

	bool bForceUpdate = false;
	if(!ParameterValue)
	{
		// If there's no element for the named parameter in array yet, add one.
		ParameterValue = new(TextureParameterValues) FTextureParameterValue;
		ParameterValue->ParameterInfo = ParameterInfo;
		ParameterValue->ExpressionGUID.Invalidate();
		bForceUpdate = true;
	}

	// Don't enqueue an update if it isn't needed
	if (bForceUpdate || ParameterValue->ParameterValue != Value)
	{
		// set as an ensure, because it is somehow possible to accidentally pass non-textures into here via blueprints...
		if (Value && ensureMsgf(Value->IsA(UTexture::StaticClass()), TEXT("Expecting a UTexture! Value='%s' class='%s'"), *Value->GetName(), *Value->GetClass()->GetName()))
		{
			ParameterValue->ParameterValue = Value;
			Value->AddToCluster(this, true);
			// Update the material instance data in the rendering thread.
			GameThread_UpdateMIParameter(this, *ParameterValue);

			// The set of textures (and their sampling scales) used by this instance has changed,
			// so the streaming-texture sampling cache must be rebuilt.
			CacheTexturesSamplingInfo();

#if WITH_EDITOR
			GetPartial<FMaterialInterfaceExtension>().OnEditorMaterialChanged();
#endif
		}
	}
}


void UMaterialInstance::ClearParameterValuesInternal(EMaterialInstanceClearParameterFlag Flags)
{
	bool bUpdateResource = false;
	if (EnumHasAnyFlags(Flags, EMaterialInstanceClearParameterFlag::Numeric))
	{
		ScalarParameterValues.Empty();
		VectorParameterValues.Empty();
		DoubleVectorParameterValues.Empty();
		bUpdateResource = true;
	}

	if (EnumHasAnyFlags(Flags, EMaterialInstanceClearParameterFlag::Texture))
	{
#if WITH_EDITOR
		ResetAllTextureParameterOverrides();
#endif
		TextureParameterValues.Empty();
		bUpdateResource = true;
	}

	if (EnumHasAnyFlags(Flags, EMaterialInstanceClearParameterFlag::Numeric))
	{
		ParameterCollectionParameterValues.Empty();
		ToonProfileParameterValues.Empty();
		MaterialCacheFieldParameterValues.Empty();
	}

	if (EnumHasAnyFlags(Flags, EMaterialInstanceClearParameterFlag::Texture))
	{
		TextureCollectionParameterValues.Empty();
		RuntimeVirtualTextureParameterValues.Empty();
		SparseVolumeTextureParameterValues.Empty();
		FontParameterValues.Empty();
	}

	if (EnumHasAnyFlags(Flags, EMaterialInstanceClearParameterFlag::Static))
	{
		StaticParametersRuntime.Empty();
#if WITH_EDITORONLY_DATA
		// Or they come back when the instance stops having a final ancestor
		GetPartial<FMaterialInterfaceExtension>().ClearFinalStash();
#if WITH_EDITOR
		if (FStaticParameterSetEditorOnlyData* EditorOnlyStaticParameters = UE::Materials::GetMaterialEditorOnlyDataHost().GetMaterialInstanceStaticParameters(*this))
		{
			EditorOnlyStaticParameters->Empty();
		}
#endif
#endif // WITH_EDITORONLY_DATA
	}

	FMaterialInstanceRenderProxy* InRenderProxy = GetInstanceRenderProxy();
	if (InRenderProxy && bUpdateResource)
	{
		ENQUEUE_RENDER_COMMAND(FClearMIParametersCommand)(
			[InRenderProxy](FRHICommandList& RHICmdList)
			{
				InRenderProxy->RenderThread_ClearParameters();
			});
	}

#if WITH_EDITOR
	GetPartial<FMaterialInterfaceExtension>().OnEditorMaterialChanged();
#endif

	InitResources();
}


#if WITH_EDITOR
void UMaterialInstance::UpdateStaticPermutation(const FStaticParameterSet& NewParameters, FMaterialInstanceBasePropertyOverrides& NewBasePropertyOverrides, const bool bForceStaticPermutationUpdate /*= false*/, FMaterialUpdateContext* MaterialUpdateContext)
{
	GetPartial<FMaterialInterfaceExtension>().UpdateStaticPermutation(NewParameters, NewBasePropertyOverrides, bForceStaticPermutationUpdate, MaterialUpdateContext);
}

void UMaterialInstance::SetPermutationParameters(const FStaticParameterSet& InParameters, FMaterialInstanceBasePropertyOverrides& InBasePropertyOverrides)
{
	FStaticParameterSet NewParameters = InParameters;

	TrimToOverriddenOnly(NewParameters.StaticSwitchParameters);
	TrimToOverriddenOnly(NewParameters.EditorOnly.StaticComponentMaskParameters);

	BasePropertyOverrides = InBasePropertyOverrides;

	UpdateOverridableBaseProperties();

	StaticParametersRuntime = NewParameters.GetRuntime();
	if (FStaticParameterSetEditorOnlyData* EditorOnlyStaticParameters = UE::Materials::GetMaterialEditorOnlyDataHost().GetMaterialInstanceStaticParameters(*this))
	{
		*EditorOnlyStaticParameters = NewParameters.EditorOnly;
	}
}

void UMaterialInstance::GetReferencedTexturesAndOverrides(TSet<const UTexture*>& InOutTextures) const
{
	for (UObject* UsedObject : GetDefaultTextures())
	{
		if (const UTexture* UsedTexture = Cast<UTexture>(UsedObject))
		{
			InOutTextures.Add(UsedTexture);
		}
	}

	// Loop on all override parameters, since child MICs might not override some parameters of parent MICs.
	const UMaterialInstance* MaterialInstance = this;
	while (MaterialInstance)
	{
		for (const FTextureParameterValue& TextureParam : MaterialInstance->TextureParameterValues)
		{
			if (TextureParam.ParameterValue)
			{
				InOutTextures.Add(TextureParam.ParameterValue);
			}
		}
		MaterialInstance = Cast<UMaterialInstance>(MaterialInstance->Parent);
	}
}

void UMaterialInstance::UpdateCachedData()
{
	// Overridden for MIC/MID
#if WITH_EDITOR
	CacheTexturesSamplingInfo();
#endif
}

void UMaterialInstance::UpdateReferencedDefaultTextures()
{
	const FStaticParameterSet& LocalStaticParameters = GetStaticParameters();
	if (bHasStaticPermutationResource || LocalStaticParameters.bHasMaterialLayers)
	{
		const FMaterialCachedExpressionData& UsedCachedData = GetCachedExpressionData();
		ReferencedDefaultTextures = UsedCachedData.EditorOnlyData->EditorReferencedDefaultTextures;
	}
	else
	{
		ReferencedDefaultTextures.Empty();
	}
}

void UMaterialInstance::UpdateStaticPermutation(const FStaticParameterSet& NewParameters, FMaterialUpdateContext* MaterialUpdateContext)
{
	UpdateStaticPermutation(NewParameters, BasePropertyOverrides, false, MaterialUpdateContext);
}

void UMaterialInstance::UpdateStaticPermutation(FMaterialUpdateContext* MaterialUpdateContext)
{
	// Force the update, since we aren't technically changing anything
	UpdateStaticPermutation(GetStaticParameters(), BasePropertyOverrides, true, MaterialUpdateContext);
}
#endif // WITH_EDITOR

void UMaterialInstance::RecacheUniformExpressions(bool bRecreateUniformBuffer) const
{
	CacheMaterialInstanceUniformExpressions(this, bRecreateUniformBuffer);
}

#if WITH_EDITOR
void UMaterialInstance::PreEditChange(FProperty* PropertyAboutToChange)
{
	UE::Materials::GetMaterialBuildHost().AsyncCache_CancelForEdit(*this);

	Super::PreEditChange(PropertyAboutToChange);

	if (PropertyAboutToChange != nullptr && PropertyAboutToChange->GetFName() == GET_MEMBER_NAME_CHECKED(UMaterialInstance, Parent))
	{
		ParentBeforeEdit = Parent;
	}
}

void UMaterialInstance::PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent)
{
	// Apply ParentBeforeEdit BEFORE Super::PostEditChangeProperty so nothing sees a rejected parent.
	if (ParentBeforeEdit.IsSet())
	{
		UE::Materials::GetMaterialBuildHost().MaterialInstance_PreEditUndo(*this);
	}

	Super::PostEditChangeProperty(PropertyChangedEvent);

	UE::Materials::GetMaterialBuildHost().MaterialInstance_PostEditChangeProperty(*this, PropertyChangedEvent);
}

void UMaterialInstance::PreEditUndo()
{
	Super::PreEditUndo();
	StaticStateBeforeUndo.Emplace(FStaticStateBeforeUndo{ GetStaticParameters(), BasePropertyOverrides });
}

void UMaterialInstance::PostEditUndo()
{
	Super::PostEditUndo();
	UE::Materials::GetMaterialBuildHost().MaterialInstance_PostEditUndo(*this);
}

bool UMaterialInstance::Modify(bool bAlwaysMarkDirty)
{
	// The editor only static parameters, layer stack included, must be recorded with the runtime ones or undo restores only half of them
	if (UObject* EditorOnly = UE::Materials::GetMaterialEditorOnlyDataHost().GetEditorOnlyDataObject(*this))
	{
		EditorOnly->Modify(bAlwaysMarkDirty);
	}
	return Super::Modify(bAlwaysMarkDirty);
}

void UMaterialInstance::PostTransacted(const FTransactionObjectEvent& TransactionEvent)
{
	Super::PostTransacted(TransactionEvent);
	UE::Materials::GetMaterialBuildHost().MaterialInstance_PostTransacted(*this, TransactionEvent);
}
#endif // WITH_EDITOR

bool UMaterialInstance::UpdateLightmassTextureTracking()
{
#if WITH_EDITOR
	return GetPartial<FMaterialInterfaceExtension>().UpdateLightmassTextureTracking();
#else
	return false;
#endif
}
bool UMaterialInstance::GetCastShadowAsMasked() const
{
	if (LightmassSettings.bOverrideCastShadowAsMasked)
	{
		return LightmassSettings.bCastShadowAsMasked;
	}

	if (Parent)
	{
		return Parent->GetCastShadowAsMasked();
	}

	return false;
}

float UMaterialInstance::GetEmissiveBoost() const
{
	if (LightmassSettings.bOverrideEmissiveBoost)
	{
		return LightmassSettings.EmissiveBoost;
	}

	if (Parent)
	{
		return Parent->GetEmissiveBoost();
	}

	return 1.0f;
}

float UMaterialInstance::GetDiffuseBoost() const
{
	if (LightmassSettings.bOverrideDiffuseBoost)
	{
		return LightmassSettings.DiffuseBoost;
	}

	if (Parent)
	{
		return Parent->GetDiffuseBoost();
	}

	return 1.0f;
}

float UMaterialInstance::GetExportResolutionScale() const
{
	if (LightmassSettings.bOverrideExportResolutionScale)
	{
		return FMath::Clamp(LightmassSettings.ExportResolutionScale, .1f, 10.0f);
	}

	if (Parent)
	{
		return FMath::Clamp(Parent->GetExportResolutionScale(), .1f, 10.0f);
	}

	return 1.0f;
}

#if WITH_EDITOR
bool UMaterialInstance::GetTexturesInPropertyChain(EMaterialProperty InProperty, TArray<UTexture*>& OutTextures,  
	TArray<FName>* OutTextureParamNames, struct FStaticParameterSet* InStaticParameterSet,
	ERHIFeatureLevel::Type InFeatureLevel, EMaterialQualityLevel::Type InQuality)
{
	if (Parent != NULL)
	{
		TArray<FName> LocalTextureParamNames;
		bool bResult = Parent->GetTexturesInPropertyChain(InProperty, OutTextures, &LocalTextureParamNames, InStaticParameterSet, InFeatureLevel, InQuality);
		if (LocalTextureParamNames.Num() > 0)
		{
			// Check textures set in parameters as well...
			for (int32 TPIdx = 0; TPIdx < LocalTextureParamNames.Num(); TPIdx++)
			{
				UTexture* ParamTexture = NULL;
				if (GetTextureParameterValue(LocalTextureParamNames[TPIdx], ParamTexture) == true)
				{
					if (ParamTexture != NULL)
					{
						OutTextures.AddUnique(ParamTexture);
					}
				}

				if (OutTextureParamNames != NULL)
				{
					OutTextureParamNames->AddUnique(LocalTextureParamNames[TPIdx]);
				}
			}
		}
		return bResult;
	}
	return false;
}
#endif // WITH_EDITOR


void UMaterialInstance::GetResourceSizeEx(FResourceSizeEx& CumulativeResourceSize)
{
	Super::GetResourceSizeEx(CumulativeResourceSize);

	if (bHasStaticPermutationResource)
	{
		for (FMaterialResource* CurrentResource : StaticPermutationMaterialResources)
		{
			CurrentResource->GetResourceSizeEx(CumulativeResourceSize);
		}
	}

	if (GetInstanceRenderProxy())
	{
		CumulativeResourceSize.AddDedicatedSystemMemoryBytes(sizeof(FMaterialInstanceRenderProxy));
		CumulativeResourceSize.AddDedicatedSystemMemoryBytes(ScalarParameterValues.Num() * sizeof(THashedMaterialParameterMap<float>::TNamedParameter));
		CumulativeResourceSize.AddDedicatedSystemMemoryBytes(VectorParameterValues.Num() * sizeof(THashedMaterialParameterMap<FLinearColor>::TNamedParameter));
		CumulativeResourceSize.AddDedicatedSystemMemoryBytes(DoubleVectorParameterValues.Num() * sizeof(THashedMaterialParameterMap<FVector4d>::TNamedParameter));
		CumulativeResourceSize.AddDedicatedSystemMemoryBytes(TextureParameterValues.Num() * sizeof(THashedMaterialParameterMap<const UTexture*>::TNamedParameter));
		CumulativeResourceSize.AddDedicatedSystemMemoryBytes(RuntimeVirtualTextureParameterValues.Num() * sizeof(THashedMaterialParameterMap<const URuntimeVirtualTexture*>::TNamedParameter));
		CumulativeResourceSize.AddDedicatedSystemMemoryBytes(SparseVolumeTextureParameterValues.Num() * sizeof(THashedMaterialParameterMap<const USparseVolumeTexture*>::TNamedParameter));
		CumulativeResourceSize.AddDedicatedSystemMemoryBytes(ToonProfileParameterValues.Num() * sizeof(THashedMaterialParameterMap<const UToonProfile*>::TNamedParameter));
		CumulativeResourceSize.AddDedicatedSystemMemoryBytes(MaterialCacheFieldParameterValues.Num() * sizeof(THashedMaterialParameterMap<const UMaterialCacheField*>::TNamedParameter));
		CumulativeResourceSize.AddDedicatedSystemMemoryBytes(FontParameterValues.Num() * sizeof(THashedMaterialParameterMap<const UTexture*>::TNamedParameter));
		CumulativeResourceSize.AddDedicatedSystemMemoryBytes(ParameterCollectionParameterValues.Num() * sizeof(THashedMaterialParameterMap<const UMaterialParameterCollection*>::TNamedParameter));

		// Record space for hash tables as well..
		if (ScalarParameterValues.Num()) CumulativeResourceSize.AddDedicatedSystemMemoryBytes(FDefaultSparseSetAllocator::GetNumberOfHashBuckets(ScalarParameterValues.Num()) * sizeof(uint16));
		if (VectorParameterValues.Num()) CumulativeResourceSize.AddDedicatedSystemMemoryBytes(FDefaultSparseSetAllocator::GetNumberOfHashBuckets(VectorParameterValues.Num()) * sizeof(uint16));
		if (DoubleVectorParameterValues.Num()) CumulativeResourceSize.AddDedicatedSystemMemoryBytes(FDefaultSparseSetAllocator::GetNumberOfHashBuckets(DoubleVectorParameterValues.Num()) * sizeof(uint16));
		if (TextureParameterValues.Num()) CumulativeResourceSize.AddDedicatedSystemMemoryBytes(FDefaultSparseSetAllocator::GetNumberOfHashBuckets(TextureParameterValues.Num()) * sizeof(uint16));
		if (RuntimeVirtualTextureParameterValues.Num()) CumulativeResourceSize.AddDedicatedSystemMemoryBytes(FDefaultSparseSetAllocator::GetNumberOfHashBuckets(RuntimeVirtualTextureParameterValues.Num()) * sizeof(uint16));
		if (SparseVolumeTextureParameterValues.Num()) CumulativeResourceSize.AddDedicatedSystemMemoryBytes(FDefaultSparseSetAllocator::GetNumberOfHashBuckets(SparseVolumeTextureParameterValues.Num()) * sizeof(uint16));
		if (ToonProfileParameterValues.Num()) CumulativeResourceSize.AddDedicatedSystemMemoryBytes(FDefaultSparseSetAllocator::GetNumberOfHashBuckets(ToonProfileParameterValues.Num()) * sizeof(uint16));
		if (MaterialCacheFieldParameterValues.Num()) CumulativeResourceSize.AddDedicatedSystemMemoryBytes(FDefaultSparseSetAllocator::GetNumberOfHashBuckets(MaterialCacheFieldParameterValues.Num()) * sizeof(uint16));
		if (FontParameterValues.Num()) CumulativeResourceSize.AddDedicatedSystemMemoryBytes(FDefaultSparseSetAllocator::GetNumberOfHashBuckets(FontParameterValues.Num()) * sizeof(uint16));
		if (ParameterCollectionParameterValues.Num()) CumulativeResourceSize.AddDedicatedSystemMemoryBytes(FDefaultSparseSetAllocator::GetNumberOfHashBuckets(ParameterCollectionParameterValues.Num()) * sizeof(uint16));
	}
}

bool UMaterialInstance::IsChildOf(const UMaterialInterface* ParentMaterialInterface) const
{
	const UMaterialInterface* Material = this;

	while (Material != ParentMaterialInterface && Material != nullptr)
	{
		const UMaterialInstance* MaterialInstance = Cast<const UMaterialInstance>(Material);
		Material = (MaterialInstance != nullptr) ? ToRawPtr(MaterialInstance->Parent) : nullptr;
	}

	return (Material != nullptr);
}


/**
	Properties of the base material. Can now be overridden by instances.
*/

uint64 UMaterialInstance::GetBasePropertyOverridesHash() const
{
	check(IsInGameThread());

	const UMaterial* Mat = GetMaterial();
	check(Mat);

	FXxHash64Builder Hash;
	bool bHasOverrides = false;
	
	auto GetPropertyOverrideHash = [&](auto InstanceValue, auto MatValue, const FString &HashString)
	{
		bool bOverridden = false;
		if constexpr(std::is_floating_point_v<decltype(InstanceValue)>)
		{
			bOverridden = !FMath::IsNearlyEqual(InstanceValue, MatValue);
		}
		else
		{
			bOverridden = InstanceValue != MatValue;
		}
		
		if (bOverridden)
		{
			Hash.Update(*HashString, HashString.NumBytesWithoutNull());
			Hash.Update(reinterpret_cast<const uint8*>(&InstanceValue), sizeof(InstanceValue));
			bHasOverrides = true;
		}
	};

	GetPropertyOverrideHash(GetOpacityMaskClipValue(), Mat->GetOpacityMaskClipValue(), TEXT("bOverride_OpacityMaskClipValue"));
	GetPropertyOverrideHash(GetBlendMode(), Mat->GetBlendMode(), TEXT("bOverride_BlendMode"));
	GetPropertyOverrideHash(GetShadingModels(), Mat->GetShadingModels(), TEXT("bOverride_ShadingModel"));
	GetPropertyOverrideHash(GetTranslucencyLightingMode(), Mat->GetTranslucencyLightingMode(), TEXT("bOverride_TranslucencyLightingMode"));
	GetPropertyOverrideHash(IsTwoSided(), Mat->IsTwoSided(), TEXT("bOverride_TwoSided"));
	GetPropertyOverrideHash(IsThinSurface(), Mat->IsThinSurface(), TEXT("bOverride_bIsThinSurface"));
	GetPropertyOverrideHash(IsDitheredLODTransition(), Mat->IsDitheredLODTransition(), TEXT("bOverride_DitheredLODTransition"));
	GetPropertyOverrideHash(GetCastDynamicShadowAsMasked(), Mat->GetCastDynamicShadowAsMasked(), TEXT("bOverride_CastDynamicShadowAsMasked"));
	GetPropertyOverrideHash(IsTranslucencyWritingVelocity(), Mat->IsTranslucencyWritingVelocity(), TEXT("bOverride_OutputTranslucentVelocity"));
	GetPropertyOverrideHash(HasPixelAnimation(), Mat->HasPixelAnimation(), TEXT("bOverride_bHasPixelAnimation"));
	GetPropertyOverrideHash(IsTessellationEnabled(), Mat->IsTessellationEnabled(), TEXT("bOverride_bEnableTessellation"));
	GetPropertyOverrideHash(GetDisplacementScaling(), Mat->GetDisplacementScaling(), TEXT("bOverride_DisplacementScaling"));
	GetPropertyOverrideHash(IsDisplacementFadeEnabled(), Mat->IsDisplacementFadeEnabled(), TEXT("bOverride_bEnableDisplacementFade"));
	GetPropertyOverrideHash(GetDisplacementFadeRange(), Mat->GetDisplacementFadeRange(), TEXT("bOverride_DisplacementFadeRange"));
	GetPropertyOverrideHash(GetMaxWorldPositionOffsetDisplacement(), Mat->GetMaxWorldPositionOffsetDisplacement(), TEXT("bOverride_MaxWorldPositionOffsetDisplacement"));
	GetPropertyOverrideHash(IsCompatibleWithLumenCardSharing(), Mat->IsCompatibleWithLumenCardSharing(), TEXT("bOverride_CompatibleWithLumenCardSharing"));
	GetPropertyOverrideHash(GetUsageFlags(), Mat->GetUsageFlags(), TEXT("bOverride_UsageFlags"));

	if (bHasOverrides)
	{
		return Hash.Finalize().Hash;
	}
	else
	{
		return 0u;
	}
}

bool UMaterialInstance::HasOverridenBaseProperties() const
{
	const UMaterial* Material = GetMaterial_Concurrent();
	if (!Parent || !Material || Material->bUsedAsSpecialEngineMaterial)
	{
		return false;
	}

	// Note that we only return true for BaseProperties that need to trigger a static permutation.
	// Must match FMaterialInstanceBasePropertyOverrides::IsPermutingOverride.
	return
		GetBlendMode() != Parent->GetBlendMode() ||
		GetShadingModels() != Parent->GetShadingModels() ||
		GetTranslucencyLightingMode() != Parent->GetTranslucencyLightingMode() ||
		IsTwoSided() != Parent->IsTwoSided() ||
		IsThinSurface() != Parent->IsThinSurface() ||
		IsDitheredLODTransition() != Parent->IsDitheredLODTransition() ||
		GetCastDynamicShadowAsMasked() != Parent->GetCastDynamicShadowAsMasked() ||
		IsTranslucencyWritingVelocity() != Parent->IsTranslucencyWritingVelocity() ||
		HasPixelAnimation() != Parent->HasPixelAnimation() ||
		IsTessellationEnabled() != Parent->IsTessellationEnabled() ||
		!FMath::IsNearlyEqual(GetOpacityMaskClipValue(), Parent->GetOpacityMaskClipValue()) ||
		GetUsageFlags() != Parent->GetUsageFlags();
}

#if WITH_EDITOR
FString UMaterialInstance::GetBasePropertyOverrideString() const
{
	FString BasePropString;
	if (HasOverridenBaseProperties())
	{
		// Only append information for the BaseProperties that cause a static permutation and are checked in HasOverridenBaseProperties().
		BasePropString.Appendf(TEXT("bOverride_OpacityMaskClipValue_%d, "), !FMath::IsNearlyEqual(GetOpacityMaskClipValue(), Parent->GetOpacityMaskClipValue()));
		BasePropString.Appendf(TEXT("bOverride_BlendMode_%d, "), (GetBlendMode() != Parent->GetBlendMode()));
		BasePropString.Appendf(TEXT("bOverride_ShadingModel_%d, "), (GetShadingModels() != Parent->GetShadingModels()));
		BasePropString.Appendf(TEXT("bOverride_TranslucencyLightingMode_%d, "), (GetTranslucencyLightingMode() != Parent->GetTranslucencyLightingMode()));
		BasePropString.Appendf(TEXT("bOverride_TwoSided_%d, "), (IsTwoSided() != Parent->IsTwoSided()));
		BasePropString.Appendf(TEXT("bOverride_bIsThinSurface_%d, "), (IsThinSurface() != Parent->IsThinSurface()));
		BasePropString.Appendf(TEXT("bOverride_DitheredLODTransition_%d, "), (IsDitheredLODTransition() != Parent->IsDitheredLODTransition()));
		BasePropString.Appendf(TEXT("bOverride_CastDynamicShadowAsMasked_%d, "), (GetCastDynamicShadowAsMasked() != Parent->GetCastDynamicShadowAsMasked()));
		BasePropString.Appendf(TEXT("bOverride_OutputTranslucentVelocity_%d "), (IsTranslucencyWritingVelocity() != Parent->IsTranslucencyWritingVelocity()));
		BasePropString.Appendf(TEXT("bOverride_bHasPixelAnimation_%d "), (HasPixelAnimation() != Parent->HasPixelAnimation()));
		BasePropString.Appendf(TEXT("bOverride_bEnableTessellation_%d "), (IsTessellationEnabled() != Parent->IsTessellationEnabled()));
		BasePropString.Appendf(TEXT("bOverride_UsageFlags_%d "), (GetUsageFlags() != Parent->GetUsageFlags()));
	}
	return BasePropString;
}
#endif

float UMaterialInstance::GetOpacityMaskClipValue() const
{
	return OpacityMaskClipValue;
}

bool UMaterialInstance::GetCastDynamicShadowAsMasked() const
{
	return bCastDynamicShadowAsMasked;
}

EBlendMode UMaterialInstance::GetBlendMode() const
{
	return BlendMode;
}

FMaterialShadingModelField UMaterialInstance::GetShadingModels() const
{
	return ShadingModels;
}

ETranslucencyLightingMode UMaterialInstance::GetTranslucencyLightingMode() const
{
	return TranslucencyLightingMode;
}

bool UMaterialInstance::IsShadingModelFromMaterialExpression() const
{
	return bIsShadingModelFromMaterialExpression;
}

bool UMaterialInstance::IsTwoSided() const
{
	return TwoSided;
}

bool UMaterialInstance::IsThinSurface() const
{
	return bIsThinSurface;
}

bool UMaterialInstance::IsTranslucencyWritingVelocity() const
{
	return bOutputTranslucentVelocity && IsTranslucentBlendMode(GetBlendMode());
}

bool UMaterialInstance::IsTranslucencyVelocityFromDepth() const
{
	return Parent ? Parent->IsTranslucencyVelocityFromDepth() : false;
}

bool UMaterialInstance::IsDitheredLODTransition() const
{
	return DitheredLODTransition;
}

FDisplacementScaling UMaterialInstance::GetDisplacementScaling() const
{
	return DisplacementScaling;
}

bool UMaterialInstance::IsDisplacementFadeEnabled() const
{
	return bEnableDisplacementFade;
}

FDisplacementFadeRange UMaterialInstance::GetDisplacementFadeRange() const
{
	return DisplacementFadeRange;
}

float UMaterialInstance::GetMaxWorldPositionOffsetDisplacement() const
{
	return MaxWorldPositionOffsetDisplacement;
}

bool UMaterialInstance::ShouldAlwaysEvaluateWorldPositionOffset() const
{
	return Parent ? Parent->ShouldAlwaysEvaluateWorldPositionOffset() : false;
}

bool UMaterialInstance::IsDeferredDecal() const
{
	return Parent ? Parent->IsDeferredDecal() : false;
}

bool UMaterialInstance::IsUIMaterial() const
{
	return Parent ? Parent->IsUIMaterial() : false;
}

bool UMaterialInstance::IsPostProcessMaterial() const
{
	return Parent ? Parent->IsPostProcessMaterial() : false;
}

bool UMaterialInstance::IsLightFunctionMaterial() const
{
	return Parent ? Parent->IsLightFunctionMaterial() : false;
}

bool UMaterialInstance::HasPixelAnimation() const
{
	return bHasPixelAnimation;
}

bool UMaterialInstance::IsMasked() const
{
	return IsMaskedBlendMode(GetBlendMode()) || (IsTranslucentOnlyBlendMode(GetBlendMode()) && GetCastDynamicShadowAsMasked());
}

bool UMaterialInstance::IsCompatibleWithLumenCardSharing() const
{
	return bCompatibleWithLumenCardSharing;
}

bool UMaterialInstance::CastsRayTracedShadows() const
{
	//#dxr_todo: do per material instance override?
	return Parent ? Parent->CastsRayTracedShadows() : true;
}

bool UMaterialInstance::IsTessellationEnabled() const
{
	return bEnableTessellation;
}

bool UMaterialInstance::HasSubstrateRoughnessTracking() const
{
	return Parent ? Parent->HasSubstrateRoughnessTracking() : true;
}

/** Checks to see if an input property should be active, based on the state of the material */
bool UMaterialInstance::IsPropertyActive(EMaterialProperty InProperty) const
{
	const UMaterial* Material = GetMaterial();
	return Material ? Material->IsPropertyActiveInDerived(InProperty, this) : false;
}

bool UMaterialInstance::HasStaticParameters() const
{
	if (!StaticParametersRuntime.IsEmpty())
	{
		return true;
	}
#if WITH_EDITOR
	const FStaticParameterSetEditorOnlyData* EditorOnlyStaticParameters = UE::Materials::GetMaterialEditorOnlyDataHost().GetMaterialInstanceStaticParameters(*this);
	if (EditorOnlyStaticParameters && !EditorOnlyStaticParameters->IsEmpty())
	{
		return true;
	}
#endif // WITH_EDITOR
	return false;
}

FStaticParameterSet UMaterialInstance::GetStaticParameters() const
{
	FStaticParameterSet Result;
	Result.GetRuntime() = StaticParametersRuntime;
#if WITH_EDITORONLY_DATA
	if (const FStaticParameterSetEditorOnlyData* EditorOnlyStaticParameters = UE::Materials::GetMaterialEditorOnlyDataHost().GetMaterialInstanceStaticParameters(*this))
	{
		Result.EditorOnly = *EditorOnlyStaticParameters;
	}
#endif // WITH_EDITORONLY_DATA
	return Result;
}

#if WITH_EDITOR

bool UMaterialInstance::TryGetUsedTexturesInCookCache(TArray<TObjectPtr<UObject>>& OutTextures)
{
	OutTextures.Empty();
	const UMaterial* BaseMaterial = GetMaterial_Concurrent();

	if (!BaseMaterial || BaseMaterial->IsDefaultMaterial())
	{
		return false;
	}

	const FMaterialCachedExpressionData& UsedCachedData = GetCachedExpressionData();
	TArray<const FMaterialResource*, TInlineAllocator<4>> MatchedResources = GetCookedCacheMaterialResources();

	for (const FMaterialResource* CurrentResource : MatchedResources)
	{
		const FMaterialUniformView CurrentSet = CurrentResource->GetUniforms();
		for (int32 TypeIndex = 0; TypeIndex < NumMaterialTextureParameterTypes; ++TypeIndex)
		{
			for (int32 TextureIndex = 0; TextureIndex < CurrentSet.GetNumTextures((EMaterialTextureParameterType)TypeIndex); ++TextureIndex)
			{
				const FMaterialTextureParameterInfo& Parameter = CurrentSet.GetTextureParameter((EMaterialTextureParameterType)TypeIndex, TextureIndex);
				FMaterialParameterMetadata SourceValue;
				bool bIsOverriden = false;

				// Do not add overriden default textures
				for (int32 ParamTypeIdx = (int32)EMaterialParameterType::Texture; (ParamTypeIdx <= (int32)EMaterialParameterType::SparseVolumeTexture) && !bIsOverriden; ++ParamTypeIdx)
				{
					bIsOverriden |= GetParameterValue((EMaterialParameterType)ParamTypeIdx, Parameter.ParameterInfo, SourceValue, EMaterialGetParameterValueFlags::CheckInstanceOverrides);
				}

				if (!bIsOverriden && UsedCachedData.EditorOnlyData->EditorReferencedDefaultTextures.IsValidIndex(Parameter.TextureIndex))
				{
					OutTextures.AddUnique(UsedCachedData.EditorOnlyData->EditorReferencedDefaultTextures[Parameter.TextureIndex]);
				}
			}
		}
	}

	const bool bValidCompilationOutput = MatchedResources.Num() > 0;
	return bValidCompilationOutput;
}

#endif // WITH_EDITOR


void UMaterialInstance::GetLightingGuidChain(bool bIncludeTextures, TArray<FGuid>& OutGuids) const
{
#if WITH_EDITOR
	if (bIncludeTextures)
	{
		GetPartial<FMaterialInterfaceExtension>().AppendReferencedTextureGuids(OutGuids);
	}
	if (Parent)
	{
		Parent->GetLightingGuidChain(bIncludeTextures, OutGuids);
	}
	Super::GetLightingGuidChain(bIncludeTextures, OutGuids);
#endif
}

#if WITH_EDITOR
void UMaterialInstance::OnCookEvent(UE::Cook::ECookEvent CookEvent, UE::Cook::FCookEventContext& CookContext)
{
	Super::OnCookEvent(CookEvent, CookContext);
	UE::Materials::GetMaterialCookHost().MaterialInstance_OnCookEvent(*this, CookEvent, CookContext);
}
#endif
bool UMaterialInstance::CalculateTexturesSamplingInfo(UTexture* Texture, FTextureSamplingInfo& OutTextureSamplingInfo) const
{
	const bool bResultIsValid = Super::CalculateTexturesSamplingInfo(Texture, OutTextureSamplingInfo);
	if (!bResultIsValid && Parent)
	{
		return Parent->CalculateTexturesSamplingInfo(Texture, OutTextureSamplingInfo);
	}
	return bResultIsValid;
}

float UMaterialInstance::GetTextureDensity(FName TextureName, const struct FMeshUVChannelInfo& UVChannelData) const
{
	ensure(UVChannelData.bInitialized);

	const float Density = Super::GetTextureDensity(TextureName, UVChannelData);
	
	// If it is not handled by this instance, try the parent
	if (!Density && Parent)
	{
		return Parent->GetTextureDensity(TextureName, UVChannelData);
	}
	return Density;
}


bool UMaterialInstance::Equivalent(const UMaterialInstance* CompareTo) const
{
	if (Parent != CompareTo->Parent ||
		bOverrideSubsurfaceProfile != CompareTo->bOverrideSubsurfaceProfile ||
		BasePropertyOverrides != CompareTo->BasePropertyOverrides ||
		NaniteOverrideMaterial.bEnableOverride != CompareTo->NaniteOverrideMaterial.bEnableOverride ||
		NaniteOverrideMaterial.GetOverrideMaterial() != CompareTo->NaniteOverrideMaterial.GetOverrideMaterial()
		)
	{
		return false;
	}

	if (!CompareValueArraysByExpressionGUID(TextureParameterValues, CompareTo->TextureParameterValues))
	{
		return false;
	}
	if (!CompareValueArraysByExpressionGUID(ScalarParameterValues, CompareTo->ScalarParameterValues))
	{
		return false;
	}
	if (!CompareValueArraysByExpressionGUID(VectorParameterValues, CompareTo->VectorParameterValues))
	{
		return false;
	}
	if (!CompareValueArraysByExpressionGUID(DoubleVectorParameterValues, CompareTo->DoubleVectorParameterValues))
	{
		return false;
	}
	if (!GetPartial<FMaterialInterfaceExtension>().AreExtensionOverridesEquivalent(*CompareTo))
	{
		return false;
	}
	if (!CompareValueArraysByExpressionGUID(RuntimeVirtualTextureParameterValues, CompareTo->RuntimeVirtualTextureParameterValues))
	{
		return false;
	}
	if (!CompareValueArraysByExpressionGUID(SparseVolumeTextureParameterValues, CompareTo->SparseVolumeTextureParameterValues))
	{
		return false;
	}
	if (!CompareValueArraysByExpressionGUID(ToonProfileParameterValues, CompareTo->ToonProfileParameterValues))
	{
		return false;
	}
	if (!CompareValueArraysByExpressionGUID(MaterialCacheFieldParameterValues, CompareTo->MaterialCacheFieldParameterValues))
	{
		return false;
	}
	if (!CompareValueArraysByExpressionGUID(FontParameterValues, CompareTo->FontParameterValues))
	{
		return false;
	}
	if (!CompareValueArraysByExpressionGUID(TextureCollectionParameterValues, CompareTo->TextureCollectionParameterValues))
	{
		return false;
	}
	if (!CompareValueArraysByExpressionGUID(ParameterCollectionParameterValues, CompareTo->ParameterCollectionParameterValues))
	{
		return false;
	}
	const FStaticParameterSet LocalStaticParameters = GetStaticParameters();
	if (!LocalStaticParameters.Equivalent(CompareTo->GetStaticParameters()))
	{
		return false;
	}

	return true;
}

bool UMaterialInstance::HasAnyParameterOverride() const
{
	// Keep this array list in sync with AreParameterOverridesValueRedundant() - a type missing here reads as "no override" and the elision gate silently drops its updates.
	return
		!TextureParameterValues.IsEmpty()
		|| !ScalarParameterValues.IsEmpty()
		|| !VectorParameterValues.IsEmpty()
		|| !DoubleVectorParameterValues.IsEmpty()
		|| !UserSceneTextureOverrides.IsEmpty()
		|| !RuntimeVirtualTextureParameterValues.IsEmpty()
		|| !SparseVolumeTextureParameterValues.IsEmpty()
		|| !TextureCollectionParameterValues.IsEmpty()
		|| !FontParameterValues.IsEmpty()
		|| !ParameterCollectionParameterValues.IsEmpty()
		|| !ToonProfileParameterValues.IsEmpty()
		|| !MaterialCacheFieldParameterValues.IsEmpty();
}

bool UMaterialInstance::IsRedundant() const
{
	if (!Parent)
	{
		return false;
	}

	if (HasAnyParameterOverride())
	{
		return false;
	}

	if (!AreNonParameterOverridesRedundant())
	{
		return false;
	}

	return true;
}

bool UMaterialInstance::IsRenderRedundant() const
{
	if (!Parent)
	{
		return false;
	}

	if (HasAnyParameterOverride())
	{
		return false;
	}

	if (!AreRenderRelevantNonParameterOverridesRedundant())
	{
		return false;
	}

	return true;
}

bool UMaterialInstance::AreNonParameterOverridesRedundant() const
{
	if (!AreRenderRelevantNonParameterOverridesRedundant())
	{
		return false;
	}

	return GetPartial<FMaterialInterfaceExtension>().AreNonRenderExtensionOverridesRedundant(*Parent);
}

bool UMaterialInstance::AreRenderRelevantNonParameterOverridesRedundant() const
{
	if (!Parent)
	{
		return false;
	}

	// Post-process blendable overrides reach the renderer only through the instance proxy (InitMIParameters).
	if (bOverrideBlendableLocation || bOverrideBlendablePriority)
	{
		return false;
	}

	if (NaniteOverrideMaterial.bEnableOverride)
	{
		// Check if we resolve to a different material to our parent
		TObjectPtr<UMaterialInterface> MyOverride = GetNaniteOverride();
		TObjectPtr<UMaterialInterface> ParentOverride = Parent->GetNaniteOverride();
		// Possible refinement: Could check if they are equivalent MIDs, or a redundant MID and its parent, but that would require loading them.
		if (MyOverride != ParentOverride)
		{
			return false;
		}
	}

	if (HasStaticParameters())
	{
		return false;
	}

	if (GetSubsurfaceProfile_Internal() != Parent->GetSubsurfaceProfile_Internal())
	{
		return false;
	}

	// With Substrate an override replaces every subsurface profile of the material, so it matters even when it is the profile compared above.
	if (Substrate::IsSubstrateEnabled() && GetSubsurfaceProfileOverride_Internal() != Parent->GetSubsurfaceProfileOverride_Internal())
	{
		return false;
	}

	// GetSpecularProfile_Internal only reports the root material's profiles; the instance override lives in GetSpecularProfileOverride_Internal, which is what the proxy reads.
	if (Substrate::IsSubstrateEnabled() && NumSpecularProfile_Internal() > 0 && GetSpecularProfileOverride_Internal() != Parent->GetSpecularProfileOverride_Internal())
	{
		return false;
	}

	if (!GetPartial<FMaterialInterfaceExtension>().AreRenderRelevantExtensionOverridesRedundant(*Parent))
	{
		return false;
	}

	// Assume that if any properties are overridden they are different to their parent
	// Keep this list in sync with the bOverride_ flags of FMaterialInstanceBasePropertyOverrides - a flag missing here reads as "no override" and the elision gate silently drops it.
	if (
	   BasePropertyOverrides.bOverride_OpacityMaskClipValue
	|| BasePropertyOverrides.bOverride_BlendMode
	|| BasePropertyOverrides.bOverride_ShadingModel
	|| BasePropertyOverrides.bOverride_TranslucencyLightingMode
	|| BasePropertyOverrides.bOverride_DitheredLODTransition
	|| BasePropertyOverrides.bOverride_CastDynamicShadowAsMasked
	|| BasePropertyOverrides.bOverride_TwoSided
	|| BasePropertyOverrides.bOverride_bIsThinSurface
	|| BasePropertyOverrides.bOverride_OutputTranslucentVelocity
	|| BasePropertyOverrides.bOverride_bHasPixelAnimation
	|| BasePropertyOverrides.bOverride_bEnableTessellation
	|| BasePropertyOverrides.bOverride_DisplacementScaling
	|| BasePropertyOverrides.bOverride_bEnableDisplacementFade
	|| BasePropertyOverrides.bOverride_DisplacementFadeRange
	|| BasePropertyOverrides.bOverride_MaxWorldPositionOffsetDisplacement
	|| BasePropertyOverrides.bOverride_CompatibleWithLumenCardSharing
	|| BasePropertyOverrides.bOverride_UsageFlags)
	{
		return false;
	}

	return true;
}
#if !UE_BUILD_SHIPPING

static void FindRedundantMICS(const TArray<FString>& Args)
{
	TArray<UObject*> MICs;
	GetObjectsOfClass(UMaterialInstance::StaticClass(), MICs);

	int32 NumRedundant = 0;
	for (int32 OuterIndex = 0; OuterIndex < MICs.Num(); OuterIndex++)
	{
		for (int32 InnerIndex = OuterIndex + 1; InnerIndex < MICs.Num(); InnerIndex++)
		{
			if (((UMaterialInstance*)MICs[OuterIndex])->Equivalent((UMaterialInstance*)MICs[InnerIndex]))
			{
				NumRedundant++;
				break;
			}
		}
	}
	UE_LOGF(LogConsoleResponse, Display, "----------------------------- %d UMaterialInstance's %d redundant ", MICs.Num(), NumRedundant);
}

static FAutoConsoleCommand FindRedundantMICSCmd(
	TEXT("FindRedundantMICS"),
	TEXT("Looks at all loaded MICs and looks for redundant ones."),
	FConsoleCommandWithArgsDelegate::CreateStatic(&FindRedundantMICS)
);

#endif


void UMaterialInstance::DumpDebugInfo(FOutputDevice& OutputDevice) const
{
	if (Parent)
	{
		if (bHasStaticPermutationResource)
		{
			for (FMaterialResource* CurrentResource : StaticPermutationMaterialResources)
			{
				CurrentResource->DumpDebugInfo(OutputDevice);
			}

#if WITH_EDITOR
			UE::Materials::GetMaterialCookHost().DumpCookedMaterialResourcesDebugInfo(*this, OutputDevice);
#endif // WITH_EDITOR
		}
		else
		{
			UE_LOGF(LogConsoleResponse, Display, "    This MIC does not have static permulations, and is therefore is just a version of the parent.");
		}
	}
}
TObjectPtr<UObject> UMaterialInstance::GetDefaultTextureAtIdx(const int32 InIdx, TMicRecursionGuard RecursionGuard)
{
#if WITH_EDITORONLY_DATA
	const TArray<TObjectPtr<UObject>>& UsedTextures = GetDefaultTextures();
#else
	const TArray<TObjectPtr<UObject>>& UsedTextures = ReferencedDefaultTextures;
#endif

	// We also look through the Parents in case there's a texture that has been forced to 
	// remain there because it is Project Private (PKG_NotExternallyReferenceable)

	if (UsedTextures.IsValidIndex(InIdx) && UsedTextures[InIdx] != nullptr)
	{
		return UsedTextures[InIdx];
	}

	if (Parent && !RecursionGuard.Contains(this))
	{
		RecursionGuard.Set(this);
		return Parent->GetDefaultTextureAtIdx(InIdx, RecursionGuard);
	}

	return nullptr;
}

void UMaterialInstance::SaveShaderStableKeys(const class ITargetPlatform* TP)
{
#if WITH_EDITOR
	FStableShaderKeyAndValue SaveKeyVal;
	SaveKeyVal.ClassNameAndObjectPath.SetCompactFullNameFromObject(this);
	UMaterial* Base = GetMaterial();
	if (Base)
	{
		SaveKeyVal.MaterialDomain = FName(*MaterialDomainString(Base->MaterialDomain));
	}
	SaveShaderStableKeysInner(TP, SaveKeyVal);
#endif
}


void UMaterialInstance::SaveShaderStableKeysInner(const class ITargetPlatform* TP, const FStableShaderKeyAndValue& InSaveKeyVal)
{
#if WITH_EDITOR
	UE::Materials::GetMaterialCookHost().MaterialInstance_SaveShaderStableKeysInner(*this, TP, InSaveKeyVal);
#endif
}
#if WITH_EDITOR
void UMaterialInstance::GetShaderTypes(EShaderPlatform Platform, const ITargetPlatform* TargetPlatform, TArray<FDebugShaderTypeInfo>& OutShaderInfo)
{
	if (bHasStaticPermutationResource)
	{
		check(IsA(UMaterialInstanceConstant::StaticClass()));
		UMaterial* BaseMaterial = GetMaterial();

		uint32 FeatureLevelsToCompile = GetFeatureLevelsToCompileForRendering();
		const EMaterialQualityLevel::Type ActiveQualityLevel = GetCachedMaterialQualityLevel();

		TArray<FMaterialResource*> ResourcesToCache;
		while (FeatureLevelsToCompile != 0)
		{
			const ERHIFeatureLevel::Type FeatureLevel = (ERHIFeatureLevel::Type)FBitSet::GetAndClearNextBit(FeatureLevelsToCompile);
			const EShaderPlatform ShaderPlatform = GShaderPlatformForFeatureLevel[FeatureLevel];

			// Only cache shaders for the quality level that will actually be used to render
			// In cooked build, there is no shader compilation but this is still needed to
			// register the loaded shadermap
			FMaterialResource* CurrentResource = FindOrCreateMaterialResource(StaticPermutationMaterialResources, BaseMaterial, this, Platform, ActiveQualityLevel);
			check(CurrentResource);
		}

		FPlatformTypeLayoutParameters LayoutParams;
		LayoutParams.InitializeForPlatform(TargetPlatform);

		for (FMaterialResource* CurrentResource : StaticPermutationMaterialResources)
		{
			CurrentResource->GetShaderTypes(LayoutParams, OutShaderInfo, FConservativeShaderParameters(CurrentResource));
		}
	}
}
#endif // WITH_EDITOR

#if WITH_EDITOR
void UMaterialInstance::BeginAllowCachingStaticParameterValues()
{
	++AllowCachingStaticParameterValuesCounter;
}

void UMaterialInstance::EndAllowCachingStaticParameterValues()
{
	check(AllowCachingStaticParameterValuesCounter > 0);
	--AllowCachingStaticParameterValuesCounter;
	if (AllowCachingStaticParameterValuesCounter == 0)
	{
		CachedStaticParameterValues.Reset();
	}
}
#endif // WITH_EDITOR

using FUniformLayerRemap = TArray<int32, TInlineAllocator<16>>;
using FUniformLayerRemaps = TArray<FUniformLayerRemap, TInlineAllocator<4>>;

// Invert the child's links, dropping layers that are no longer present in either cached stack.
static FUniformLayerRemap GetParentUniformLayerRemap(const UMaterialInstance& Child, const FUniformLayerRemap& ChildRemap)
{
	FUniformLayerRemap ParentRemap;
	if (Child.Parent && !ChildRemap.IsEmpty())
	{
		const UMaterialInstance* ParentInstance = Cast<UMaterialInstance>(Child.Parent);
		const int32 NumParentLayers = ParentInstance
			? ParentInstance->GetCachedInstanceData().ParentLayerIndexRemap.Num()
			: Child.Parent->GetCachedExpressionData().MaterialLayers.Layers.Num();
		ParentRemap.Init(INDEX_NONE, NumParentLayers);
		const TArray<int32>& Links = Child.GetCachedInstanceData().ParentLayerIndexRemap;
		for (int32 Index = 0; Index < Links.Num(); ++Index)
		{
			if (ParentRemap.IsValidIndex(Links[Index]) && ChildRemap.IsValidIndex(Index))
			{
				ParentRemap[Links[Index]] = ChildRemap[Index];
			}
		}
	}
	return ParentRemap;
}

static bool IsCompleteUniformLayerRemap(const FUniformLayerRemap& Map, int32 NumLayers)
{
	if (NumLayers <= 0 || Map.Num() != NumLayers || Map[0] != 0)
	{
		return false;
	}
	FUniformLayerRemap Seen;
	Seen.Init(0, NumLayers);
	for (int32 Layer : Map)
	{
		if (!Seen.IsValidIndex(Layer) || Seen[Layer])
		{
			return false;
		}
		Seen[Layer] = 1;
	}
	return true;
}

// Follow the destination's inherited layers up to the nearest shared ancestor, then back down
// to the source. Layer slot numbers alone do not identify a layer across different stacks.
static bool TryBuildUniformLayerRemaps(const UMaterialInstance& Destination, TArrayView<UMaterialInterface* const> Hierarchy,
	FUniformLayerRemaps& OutRemaps)
{
	const int32 NumLayers = Destination.GetCachedInstanceData().ParentLayerIndexRemap.Num();
	if (!NumLayers || Hierarchy.Num() < 2 || !Hierarchy.Last()->IsA<UMaterial>() || Hierarchy.IndexOfByKey(&Destination) != INDEX_NONE)
	{
		return false;
	}

	FUniformLayerRemap Remap;
	for (int32 Layer = 0; Layer < NumLayers; ++Layer)
	{
		Remap.Add(Layer);
	}
	FMaterialInheritanceChain DestinationChain;
	Destination.GetMaterialInheritanceChain(DestinationChain);
	int32 CommonIndex = INDEX_NONE;
	for (const UMaterialInstance* Instance : DestinationChain.MaterialInstances)
	{
		CommonIndex = Hierarchy.IndexOfByKey(Instance);
		if (CommonIndex != INDEX_NONE)
		{
			break;
		}
		Remap = GetParentUniformLayerRemap(*Instance, Remap);
		if (!IsCompleteUniformLayerRemap(Remap, NumLayers))
		{
			return false;
		}
	}
	if (CommonIndex == INDEX_NONE)
	{
		return false;
	}
	for (int32 Index = CommonIndex - 1; Index >= 0; --Index)
	{
		const auto& Links = CastChecked<UMaterialInstance>(Hierarchy[Index])->GetCachedInstanceData().ParentLayerIndexRemap;
		FUniformLayerRemap ChildRemap;
		for (int32 ParentIndex : Links)
		{
			ChildRemap.Add(Remap.IsValidIndex(ParentIndex) ? Remap[ParentIndex] : INDEX_NONE);
		}
		Remap = MoveTemp(ChildRemap);
		if (!IsCompleteUniformLayerRemap(Remap, NumLayers))
		{
			return false;
		}
	}

	// Walk back up through the source so an ancestor cannot reintroduce a layer the source removed.
	OutRemaps.SetNum(Hierarchy.Num() - 1);
	OutRemaps[0] = MoveTemp(Remap);
	for (int32 Index = 1; Index < OutRemaps.Num(); ++Index)
	{
		OutRemaps[Index] = GetParentUniformLayerRemap(*CastChecked<UMaterialInstance>(Hierarchy[Index - 1]), OutRemaps[Index - 1]);
		if (!IsCompleteUniformLayerRemap(OutRemaps[Index], NumLayers))
		{
			return false;
		}
	}
	return true;
}

template<typename ParameterType, typename KeyType>
static void MergeParameterOverrides(TArray<ParameterType>& ParameterValues, const TArray<ParameterType>& SourceParameterValues,
	TMap<KeyType, int32>& ExistingIndices, const FUniformLayerRemap* Remap)
{
	if (SourceParameterValues.IsEmpty())
	{
		return;
	}

	const auto GetKey = [](const FMaterialParameterInfo& Info) -> KeyType
	{
		if constexpr (std::is_same_v<KeyType, FName>)
		{
			return Info.Name;
		}
		else
		{
			return Info;
		}
	};
	ExistingIndices.Reset();
	ExistingIndices.Reserve(ParameterValues.Num() + SourceParameterValues.Num());
	for (int32 Index = 0; Index < ParameterValues.Num(); ++Index)
	{
		ExistingIndices.FindOrAdd(GetKey(ParameterValues[Index].ParameterInfo), Index);
	}

	for (const ParameterType& SourceParameter : SourceParameterValues)
	{
		FMaterialParameterInfo Info = SourceParameter.ParameterInfo;
		if constexpr (std::is_same_v<KeyType, FMaterialParameterInfo>)
		{
			verify(SourceParameter.ParameterInfo.RemapLayerIndex(*Remap, Info));
		}

		// If the parameter already exists, override it
		const KeyType Key = GetKey(Info);
		if (const int32* ExistingIndex = ExistingIndices.Find(Key))
		{
			ParameterValues[*ExistingIndex].ParameterValue = SourceParameter.ParameterValue;
		}
		else
		{
			// Instance has introduced a new parameter via static param set
			ExistingIndices.Add(Key, ParameterValues.Num());
			ParameterValues.Add_GetRef(SourceParameter).ParameterInfo = Info;
		}
	}
}


void UMaterialInstance::CopyMaterialUniformParametersInternal(UMaterialInterface* Source)
{
	LLM_SCOPE(ELLMTag::MaterialInstance);
	SCOPE_CYCLE_COUNTER(STAT_MaterialInstance_CopyUniformParamsInternal)

	if ((Source == nullptr) || (Source == this))
	{
		return;
	}

	Source->FinishPendingShaderMaps();

	ClearParameterValuesInternal();

	if (!FPlatformProperties::IsServerOnly())
	{
		// Build the chain as we don't know which level in the hierarchy will override which parameter
		TArray<UMaterialInterface*> Hierarchy;
		UMaterialInterface* NextSource = Source;
		while (NextSource)
		{
			Hierarchy.Add(NextSource);
			if (UMaterialInstance* AsInstance = Cast<UMaterialInstance>(NextSource))
			{
				NextSource = AsInstance->Parent;
			}
			else
			{
				NextSource = nullptr;
			}
		}

		FUniformLayerRemaps LayerRemaps;
		bool bUseLinkedOverrides = TryBuildUniformLayerRemaps(*this, Hierarchy, LayerRemaps);
		// Decide once for the entire copy. A late invalid key must not leave a partly remapped result.
		for (int32 Index = 0; bUseLinkedOverrides && Index < LayerRemaps.Num(); ++Index)
		{
			const int32 NumLayers = LayerRemaps[Index].Num();
			const auto ValidKeys = [NumLayers](const auto& Values)
			{
				for (const auto& Value : Values)
				{
					const FMaterialParameterInfo& Info = Value.ParameterInfo;
					switch (Info.Association)
					{
					case EMaterialParameterAssociation::GlobalParameter:
						if (Info.Index != INDEX_NONE) { return false; }
						break;
					case EMaterialParameterAssociation::LayerParameter:
						if (Info.Index < 0 || Info.Index >= NumLayers) { return false; }
						break;
					case EMaterialParameterAssociation::BlendParameter:
						if (Info.Index < 0 || Info.Index >= NumLayers - 1) { return false; }
						break;
					default:
						return false;
					}
				}
				return true;
			};
			const UMaterialInstance* Instance = CastChecked<UMaterialInstance>(Hierarchy[Index]);
			bUseLinkedOverrides = ValidKeys(Instance->ScalarParameterValues)
				&& ValidKeys(Instance->VectorParameterValues)
				&& ValidKeys(Instance->DoubleVectorParameterValues)
				&& ValidKeys(Instance->TextureParameterValues)
				&& ValidKeys(Instance->RuntimeVirtualTextureParameterValues)
				&& ValidKeys(Instance->SparseVolumeTextureParameterValues)
				&& ValidKeys(Instance->ToonProfileParameterValues)
				&& ValidKeys(Instance->MaterialCacheFieldParameterValues)
				&& ValidKeys(Instance->ParameterCollectionParameterValues);
		}

		// Walk chain from material base overriding discovered values. Worst case
		// here is a long instance chain with every value overridden on every level
		TMap<FMaterialParameterInfo, int32> ExistingIndices;
		TMap<FName, int32> ExistingNames;
		for (int Index = Hierarchy.Num() - 1; Index >= 0; --Index)
		{
			UMaterialInterface* Interface = Hierarchy[Index];

			// For instances override existing data
			if (UMaterialInstance* AsInstance = Cast<UMaterialInstance>(Interface))
			{
				const auto Merge = [&](auto& Values, const auto& Overrides)
				{
					if (bUseLinkedOverrides)
					{
						MergeParameterOverrides(Values, Overrides, ExistingIndices, &LayerRemaps[Index]);
					}
					else
					{
						MergeParameterOverrides(Values, Overrides, ExistingNames, nullptr);
					}
				};
				Merge(ScalarParameterValues, AsInstance->ScalarParameterValues);
				Merge(VectorParameterValues, AsInstance->VectorParameterValues);
				Merge(DoubleVectorParameterValues, AsInstance->DoubleVectorParameterValues);
				Merge(TextureParameterValues, AsInstance->TextureParameterValues);
				Merge(RuntimeVirtualTextureParameterValues, AsInstance->RuntimeVirtualTextureParameterValues);
				Merge(SparseVolumeTextureParameterValues, AsInstance->SparseVolumeTextureParameterValues);
				Merge(ToonProfileParameterValues, AsInstance->ToonProfileParameterValues);
				Merge(MaterialCacheFieldParameterValues, AsInstance->MaterialCacheFieldParameterValues);
				Merge(ParameterCollectionParameterValues, AsInstance->ParameterCollectionParameterValues);
				// Fonts and TextureCollections are intentionally not copied here
			}
			else if (UMaterial* AsMaterial = Cast<UMaterial>(Interface))
			{
				// A static-permutation source uses its own resources, but these defaults come from the base material.
				AsMaterial->FinishPendingShaderMaps();

				// Material should be the base and only append new parameters
				checkSlow(ScalarParameterValues.Num() == 0);
				checkSlow(VectorParameterValues.Num() == 0);
				checkSlow(DoubleVectorParameterValues.Num() == 0);
				checkSlow(TextureParameterValues.Num() == 0);
				checkSlow(RuntimeVirtualTextureParameterValues.Num() == 0);
				checkSlow(SparseVolumeTextureParameterValues.Num() == 0);
				checkSlow(ToonProfileParameterValues.Num() == 0);
				checkSlow(MaterialCacheFieldParameterValues.Num() == 0);
				checkSlow(ParameterCollectionParameterValues.Num() == 0);

				// A base material is outered to its package, not a world, so it is read at the running shader platform.
				const FMaterialResource* MaterialResource = AsMaterial->GetMaterialResource(GMaxRHIShaderPlatform);

				if (MaterialResource)
				{
					// The base is visited before any instance. Preserve historical default seeding
					// and use the same name lookup for every override if any default is scoped.
					for (const FMaterialNumericParameterInfo& Parameter : MaterialResource->GetUniformNumericParameterExpressions())
					{
						bUseLinkedOverrides &= Parameter.ParameterInfo.Association == EMaterialParameterAssociation::GlobalParameter;
						const UE::Shader::FValue DefaultValue = MaterialResource->GetUniforms().GetDefaultParameterValue(Parameter.ParameterType, Parameter.DefaultValueOffset);
						const FMaterialParameterMetadata Meta(Parameter.ParameterType, DefaultValue);
						AddParameterValueInternal(Parameter.ParameterInfo.GetName(), Meta);
					}

					// Textures
					for (int32 TypeIndex = 0; TypeIndex < NumMaterialTextureParameterTypes; TypeIndex++)
					{
						for (const FMaterialTextureParameterInfo& Parameter : MaterialResource->GetUniformTextureExpressions((EMaterialTextureParameterType)TypeIndex))
						{
							bUseLinkedOverrides &= Parameter.ParameterInfo.Association == EMaterialParameterAssociation::GlobalParameter;
							if (!Parameter.ParameterInfo.Name.IsNone())
							{
								FTextureParameterValue* ParameterValue = new(TextureParameterValues) FTextureParameterValue;
								ParameterValue->ParameterInfo.Name = Parameter.ParameterInfo.GetName();
								Parameter.GetGameThreadTextureValue(AsMaterial, *MaterialResource, static_cast<UTexture*&>(ParameterValue->ParameterValue));
							}
						}
					}
				}
			}
		}

		InitResourcesAfterOverrideCopy();
	}

#if WITH_EDITOR
	GetPartial<FMaterialInterfaceExtension>().OnEditorMaterialChanged();
#endif
}
#if WITH_EDITOR
void UMaterialInstance::OverrideTextureParameterValue(const UTexture* InTextureToOverride, UTexture* OverrideTexture)
{
	int32 OverrideIndex = -1;

	// Find an existing texture parameter override if it exists
	// Iterate backwards to match ResetAllTextureParameterOverrides
	for (int32 i = TransientTextureParameterOverrides.Num() - 1; i >= 0; --i)
	{
		FTextureParameterOverride* CurrentOverride = &TransientTextureParameterOverrides[i];
		if (CurrentOverride->PreviousTexture == InTextureToOverride)
		{
			OverrideIndex = i;
			break;
		}
	}

	if (OverrideTexture == nullptr)
	{
		// Remove our entry from the overrides
		if (OverrideIndex != -1)
		{
			// Swap with previous
			OverrideTextureParameterValueInternal(TransientTextureParameterOverrides[OverrideIndex].OverrideTexture, TransientTextureParameterOverrides[OverrideIndex].PreviousTexture);
			TransientTextureParameterOverrides.RemoveAt(OverrideIndex);
		}
	}
	else
	{
		// Only cache if we actually have this texture as a parameter
		TObjectPtr<UTexture> OldTexture = OverrideTextureParameterValueInternal(InTextureToOverride, OverrideTexture);
		if (OverrideIndex == -1 && OldTexture != nullptr)
		{
			int32 NewArraySize = TransientTextureParameterOverrides.Add(FTextureParameterOverride(OldTexture, OverrideTexture));
			OverrideIndex = NewArraySize - 1;
		}
	}

	UMaterialInstance* ParentInstance = Parent.Get() ? Cast<UMaterialInstance>(Parent) : nullptr;
	if (ParentInstance)
	{
		uint32 OldParentParameterOverrideCount = ParentInstance->TransientTextureParameterOverrides.Num();
		ParentInstance->OverrideTextureParameterValue(InTextureToOverride, OverrideTexture);

		// Make sure to update ourself since the parent changed
		if (OldParentParameterOverrideCount != ParentInstance->TransientTextureParameterOverrides.Num())
		{
			FMaterialInstanceRenderProxy* LocalRenderProxy = GetInstanceRenderProxy();
			if (LocalRenderProxy)
			{
				ENQUEUE_RENDER_COMMAND(RefreshMIParameterValue)
					(
						[LocalRenderProxy](FRHICommandListImmediate& RHICmdList)
						{
							LocalRenderProxy->CacheUniformExpressions(RHICmdList, false);
						}
				);
			}
#if WITH_EDITOR
			GetPartial<FMaterialInterfaceExtension>().OnEditorMaterialChanged();
#endif
		}

	}
}

TObjectPtr<UTexture> UMaterialInstance::OverrideTextureParameterValueInternal(const UTexture* InTextureToOverride, UTexture* OverrideTexture)
{
	TObjectPtr<UTexture> OldTexture = nullptr;
	for (int32 i = 0; i < TextureParameterValues.Num(); ++i)
	{
		if (TextureParameterValues[i].ParameterValue == InTextureToOverride)
		{
			// Do not break early because there could be multiple references to the same texture
			TObjectPtr<class UTexture> OldParameterValue = TextureParameterValues[i].ParameterValue;
			SetTextureParameterValueInternal(TextureParameterValues[i].ParameterInfo, OverrideTexture);
			OldTexture = OldParameterValue;
		}
	}

	return OldTexture;
}

void UMaterialInstance::ResetAllTextureParameterOverrides()
{
	// Iterate backwards as textures are removed and the array is shifted
	for (int32 i = TransientTextureParameterOverrides.Num() - 1; i >= 0; --i)
	{
		OverrideTextureParameterValue(TransientTextureParameterOverrides[i].PreviousTexture, nullptr);
	}

	UMaterialInstance* ParentInstance = Parent.Get() ? Cast<UMaterialInstance>(Parent) : nullptr;
	if (ParentInstance)
	{
		ParentInstance->ResetAllTextureParameterOverrides();
	}
}
#endif

bool UMaterialInstance::GetTextureParameterValue(const FHashedMaterialParameterInfo& ParameterInfo, class UTexture*& OutValue, bool bOveriddenOnly) const
{
	bool bResult = Super::GetTextureParameterValue(ParameterInfo, OutValue, bOveriddenOnly);
#if WITH_EDITOR
	// See if there is an override in place, if there is, replace it with the original
	if (bResult)
	{
		for (int32 i = 0; i < TransientTextureParameterOverrides.Num(); ++i)
		{
			if (TransientTextureParameterOverrides[i].OverrideTexture == OutValue)
			{
				OutValue = TransientTextureParameterOverrides[i].PreviousTexture.Get();
			}
		}
	}
#endif

	return bResult;
}

