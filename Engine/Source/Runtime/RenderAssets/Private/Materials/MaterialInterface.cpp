// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

/*=============================================================================
	MaterialInterface.cpp: UMaterialInterface implementation.
=============================================================================*/

#include "Materials/MaterialInterface.h"

#include "Async/UniqueLock.h"
#include "AutoRTFM.h"
#include "CachedSystemScalabilityCVars.h"
#include "Cooker/CookCommandLine.h"
#include "DataDrivenShaderPlatformInfo.h"
#include "Engine/AssetUserData.h"
#include "Engine/SpecularProfile.h"
#include "Engine/SubsurfaceProfile.h"
#include "Engine/Texture2D.h"
#include "Engine/TextureCollection.h"
#include "Interfaces/ITargetPlatform.h"
#include "MaterialCachedData.h"
#include "MaterialDomain.h"
#include "MaterialShaderQualitySettings.h"
#include "MaterialShared.h"
#include "Materials/IMaterialBuildHost.h"
#include "Materials/IMaterialEditorOnlyDataHost.h"
#include "Materials/Material.h"
#include "Materials/MaterialInterfaceExtension.h"
#include "Materials/MaterialRenderProxy.h"
#include "Materials/MaterialSharedInternal.h"
#include "Materials/MaterialTexturesSamplingCacheRefresh.h"
#include "MeshUVChannelInfo.h"
#include "Misc/CommandLine.h"
#include "Misc/ScopeRWLock.h"
#include "ProfilingDebugging/CookStats.h"
#include "RenderUtils.h"
#include "RenderingThread.h"
#include "ShaderPlatformQualitySettings.h"
#include "Streaming/TextureStreamingCVars.h"
#include "Streaming/TextureStreamingLimits.h"
#include "UObject/ArchiveCookContext.h"
#include "UObject/AssetRegistryTagsContext.h"
#include "UObject/ICookInfo.h"
#include "UObject/ObjectKey.h"
#include "UObject/ObjectSaveContext.h"
#include "UObject/ObjectSaveOverride.h"
#include "UObject/Package.h"
#include "UObject/PropertyPortFlags.h"
#include "UObject/UE5ReleaseStreamObjectVersion.h"
#include "UObject/UObjectIterator.h"

#if WITH_EDITOR
#include "Engine/ITextureHost.h"
#include "Materials/IMaterialCookHost.h"
#include "Materials/MaterialInterfaceEditorEvents.h"
#include "Misc/AssetAccessRestrictions.h"
#include "Misc/PackageName.h"
#endif

namespace UE::Materials::Private
{
	struct FRegisteredMaterialImplementer
	{
		UClass* Class = nullptr;
		IMaterial* (*Resolve)(UObject*) = nullptr;
	};

	// Registration happens during module startup, before any resolution runs; reads are unguarded.
	static TArray<FRegisteredMaterialImplementer, TInlineAllocator<2>> GMaterialImplementers;
}

IMaterial* IMaterial::FromObject(UObject* Object)
{
	if (UMaterialInterface* MaterialInterface = Cast<UMaterialInterface>(Object))
	{
		return MaterialInterface;
	}

	if (Object)
	{
		for (const UE::Materials::Private::FRegisteredMaterialImplementer& Implementer : UE::Materials::Private::GMaterialImplementers)
		{
			if (Object->IsA(Implementer.Class))
			{
				return Implementer.Resolve(Object);
			}
		}
	}

	return nullptr;
}

void IMaterial::RegisterImplementer(UClass* Class, IMaterial* (*InResolve)(UObject*))
{
	UE::Materials::Private::GMaterialImplementers.Add({ Class, InResolve });
}

void IMaterial::UnregisterImplementer(UClass* Class)
{
	UE::Materials::Private::GMaterialImplementers.RemoveAll([Class](const UE::Materials::Private::FRegisteredMaterialImplementer& Implementer)
	{
		return Implementer.Class == Class;
	});
}

#include UE_INLINE_GENERATED_CPP_BY_NAME(MaterialInterface)

DECLARE_CYCLE_STAT(TEXT("MaterialInterface StripUnusedDefaultTextures"), STAT_MaterialInterface_StripUnusedDefaultTextures, STATGROUP_Shaders);

#define LOCTEXT_NAMESPACE "MaterialInterface"

/** 
 * This is used to deprecate data that has been built with older versions.
 * To regenerate the data, commands like "BUILDMATERIALTEXTURESTREAMINGDATA" can be used in the editor.
 * Ideally the data would be stored the DDC instead of the asset, but this is not yet  possible because it requires the GPU.
 */
#define MATERIAL_TEXTURE_STREAMING_DATA_VERSION 1

//////////////////////////////////////////////////////////////////////////

UEnum* UMaterialInterface::SamplerTypeEnum = nullptr;

//////////////////////////////////////////////////////////////////////////

#if WITH_EDITOR
static bool GShouldStripUnusedDefaultTextures = true;
static FAutoConsoleVariableRef CVarStripUnusedDefaultTextures(
	TEXT("r.Material.StripUnusedDefaultTextures"),
	GShouldStripUnusedDefaultTextures,
	TEXT("If enabled, unused Default textures will be discarded at cook time.\n"),
	ECVF_ReadOnly);

// Used to eliminate programmatic transient package dependencies to enable editor time validation private ones
static bool GSkipSavingInlinedReferencesInEditor = true;
static FAutoConsoleVariableRef CVarSkipSavingInlinedReferencesInEditor(
	TEXT("r.Material.SkipSavingInlinedReferencesInEditor"),
	GSkipSavingInlinedReferencesInEditor,
	TEXT("If enabled, ReferencedDefaultTextures and all hard object references in the cached expression data are excluded from non-cook (editor) package saves.\n"),
	ECVF_Default);
#endif

bool IsHairStrandsGeometrySupported(const EShaderPlatform Platform)
{
	check(Platform != SP_NumPlatforms);

	return FDataDrivenShaderPlatformInfo::GetSupportsHairStrandGeometry(Platform)
		&& IsFeatureLevelSupported(Platform, ERHIFeatureLevel::SM5);
}

bool IsCompatibleWithHairStrands(const FMaterial* Material, const ERHIFeatureLevel::Type FeatureLevel)
{
	return
		ERHIFeatureLevel::SM5 <= FeatureLevel &&
		Material && Material->IsUsedWithHairStrands() && 
		IsOpaqueOrMaskedBlendMode(*Material);
}

bool IsCompatibleWithHairStrands(EShaderPlatform Platform, const FMaterialShaderParameters& Parameters)
{
	return
		IsHairStrandsGeometrySupported(Platform) &&
		Parameters.bIsUsedWithHairStrands &&
		IsOpaqueOrMaskedBlendMode(Parameters);
}

EMaterialQualityLevel::Type GetCurrentMaterialQualityLevelChecked()
{
	checkf(!IsRunningCookCommandlet(), TEXT("Calling GetCurrentMaterialQualityLevelChecked while inside a cook commandlet is not correct, as it will return the cookers MaterialQualityLevel and not the MaterialQualityLevel you are cooking for"));
	return GetCachedMaterialQualityLevel();
}

EMaterialQualityLevel::Type GetCachedMaterialQualityLevel()
{
	return AreCachedScalabilityCVarsInitialized() ? GetCachedScalabilityCVars().MaterialQualityLevel : EMaterialQualityLevel::High;
}

static EMaterialGetParameterValueFlags MakeParameterValueFlags(bool bOveriddenOnly)
{
	EMaterialGetParameterValueFlags Result = EMaterialGetParameterValueFlags::CheckInstanceOverrides;
	if (!bOveriddenOnly)
	{
		Result |= EMaterialGetParameterValueFlags::CheckNonOverrides;
	}
	return Result;
}

#if WITH_EDITORONLY_DATA

// Give the MaterialInterface's EditorOnlyData the name EditorOnlyDataName, returns false if it fails.
// Any other object already using that name is first renamed and moved to the transient package, and marked as garbage unless it is rooted.
static bool SafeRenameEditorOnlyData(UMaterialInterface* MaterialInterface, const FString& EditorOnlyDataName, bool bLogMessageIfRenamed)
{
	UObject* EditorOnlyCurrent = UE::Materials::GetMaterialEditorOnlyDataHost().GetEditorOnlyDataObject(*MaterialInterface);
	UObject* EditorOnlyWithIncorrectName = StaticFindObject(/*Class=*/ nullptr, MaterialInterface, *EditorOnlyDataName, EFindObjectFlags::ExactClass);
	if (EditorOnlyWithIncorrectName && EditorOnlyWithIncorrectName != EditorOnlyCurrent)
	{
		const bool bIsRooted = EditorOnlyWithIncorrectName->IsRooted();
		if (bIsRooted)
		{
			UE_LOGF(LogMaterial, Display, "MaterialInterface '%ls' editor only data ('%ls') was rooted, "
					"so it was renamed and moved to the transient package without being marked as garbage.", *MaterialInterface->GetName(), *EditorOnlyWithIncorrectName->GetName());
		}
		FName UniqueDummyName = MakeUniqueObjectName(GetTransientPackage(), EditorOnlyWithIncorrectName->GetClass());
		EditorOnlyWithIncorrectName->Rename(*UniqueDummyName.ToString(), GetTransientPackage(), REN_NonTransactional | REN_DontCreateRedirectors | REN_AllowPackageLinkerMismatch);
		if (!bIsRooted)
		{
			EditorOnlyWithIncorrectName->MarkAsGarbage();
		}
	}

	if (EditorOnlyCurrent && EditorOnlyCurrent->GetName() != EditorOnlyDataName)
	{
		const FString OriginalName = EditorOnlyCurrent->GetName();
		const bool bRenamed = EditorOnlyCurrent->Rename(*EditorOnlyDataName, nullptr, REN_NonTransactional | REN_DontCreateRedirectors);
		if (bLogMessageIfRenamed)
		{
			UE_LOGF(LogMaterial, Display, "MaterialInterface %ls has an incorrectly named EditorOnlyData '%ls'. "
					"This may cause issues when running the editor on cooked data. %s it to the correct name '%ls'.",
					*MaterialInterface->GetName(), *OriginalName,
					(bRenamed ? "Successfully renamed" : "Failed renaming"), *EditorOnlyDataName);
		}
		return bRenamed;
	}

	return true;
}

#endif

//////////////////////////////////////////////////////////////////////////

UMaterialInterface::UMaterialInterface() = default;

UMaterialInterface::UMaterialInterface(FVTableHelper& Helper)
	: Super(Helper)
{
}

UMaterialInterface::~UMaterialInterface()
{
}

UMaterialInterface::UMaterialInterface(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	if (!HasAnyFlags(RF_ClassDefaultObject))
	{
		MaterialDomainString(MD_Surface); // find the enum for this now before we start saving

		InitDefaultMaterials();

		if (SamplerTypeEnum == nullptr)
		{
			SamplerTypeEnum = StaticEnum<EMaterialSamplerType>();
			check(SamplerTypeEnum);
		}

		SetLightingGuid();
	}
}

void UMaterialInterface::Serialize(FArchive& Ar)
{
	Ar.UsingCustomVersion(FUE5ReleaseStreamObjectVersion::GUID);

#if WITH_EDITOR
	if (FArchiveCookContext* CookContext = Ar.GetCookContext())
	{
		// Mark whether this material is part of the base game or of a DLC shipped with the base game.
		// This provides information on whether it is safe to be used as a parent safely in child modules.
		bIncludedInBaseGame = Ar.GetCookContext()->GetCookingDLC() == UE::Cook::ECookingDLC::No;
	}
#endif

	Super::Serialize(Ar);

	bool bSavedCachedExpressionData = false;
	if (Ar.CustomVer(FUE5ReleaseStreamObjectVersion::GUID) >= FUE5ReleaseStreamObjectVersion::MaterialInterfaceSavedCachedData)
	{
		if ((Ar.IsCooking() || (FPlatformProperties::RequiresCookedData() && Ar.IsSaving() && (Ar.GetPortFlags() & PPF_Duplicate))) && (bool)CachedExpressionData)
		{
			bSavedCachedExpressionData = true;
		}

		Ar << bSavedCachedExpressionData;
	}

	if (bSavedCachedExpressionData)
	{
		if (Ar.IsLoading())
		{
			CachedExpressionData.Reset(new FMaterialCachedExpressionData());
			bLoadedCachedExpressionData = true;
#if WITH_EDITORONLY_DATA
			UE::Materials::GetMaterialEditorOnlyDataHost().SetCachedExpressionData(*this, CachedExpressionData->EditorOnlyData);
#endif
		}
		else
		{
#if WITH_EDITOR
			GetPartial<FMaterialInterfaceEditorEvents>().ValidateCachedExpressionData(*CachedExpressionData);
#endif
		}

		check(CachedExpressionData);
		UScriptStruct* Struct = FMaterialCachedExpressionData::StaticStruct();
		Struct->SerializeTaggedProperties(Ar, (uint8*)CachedExpressionData.Get(), Struct, nullptr);

#if WITH_EDITOR
		GetPartial<FMaterialInterfaceExtension>().OnEditorMaterialChanged();
#endif
	}
    // we don't consider bLoadedCachedExpressionData here because in editor we call UpdateCachedExpressionData which can
    // create CachedExpressionData if it wasn't serialized
	else if (Ar.IsObjectReferenceCollector() && CachedExpressionData)
	{
 		UScriptStruct* Struct = FMaterialCachedExpressionData::StaticStruct();
 		Struct->SerializeTaggedProperties(Ar, (uint8*)CachedExpressionData.Get(), Struct, nullptr);
	}
}

void UMaterialInterface::PostLoad()
{
	Super::PostLoad();
	
	PostLoadDefaultMaterials();

#if WITH_EDITORONLY_DATA
	if (GetPartial<FMaterialInterfaceExtension>().IsTextureStreamingDataOutdated(MATERIAL_TEXTURE_STREAMING_DATA_VERSION))
	{
		TextureStreamingData.Empty();
	}
#endif // WITH_EDITORONLY_DATA
}

#if WITH_EDITORONLY_DATA
void UMaterialInterface::DeclareConstructClasses(TArray<FTopLevelAssetPath>& OutConstructClasses, const UClass* SpecificSubclass)
{
	Super::DeclareConstructClasses(OutConstructClasses, SpecificSubclass);
	if (const UClass* EditorOnlyDataClass = UE::Materials::GetMaterialEditorOnlyDataHost().GetEditorOnlyDataClass(*GetDefault<UMaterialInterface>()))
	{
		OutConstructClasses.Add(FTopLevelAssetPath(EditorOnlyDataClass));
	}
}
#endif

const FMaterialCachedExpressionData& UMaterialInterface::GetCachedExpressionData(TMicRecursionGuard) const
{
	const FMaterialCachedExpressionData* LocalData = CachedExpressionData.Get();
	return LocalData ? *LocalData : FMaterialCachedExpressionData::EmptyData;
}

#if WITH_EDITORONLY_DATA
int32 UMaterialInterface::GetDefaultTextureIdx(UObject* InTexture) const
{
	const FMaterialCachedExpressionData& UsedCachedData = GetCachedExpressionData();
	return UsedCachedData.GetDefaultTextureIdx(InTexture);
}

bool UMaterialInterface::ContainsDefaultTexture(UObject* InTexture) const
{
	return GetDefaultTextureIdx(InTexture) != INDEX_NONE;
}

const TArray<TObjectPtr<UObject>>& UMaterialInterface::GetDefaultTextures() const
{
	const FMaterialCachedExpressionData& UsedCachedData = GetCachedExpressionData();

	// Can happen inside a Material with bLoadedCachedExpressionData and no EditorOnlyData
	if (UsedCachedData.EditorOnlyData->EditorReferencedDefaultTextures.Num() == 0)
	{
		return ReferencedDefaultTextures;
	}

	return UsedCachedData.EditorOnlyData->EditorReferencedDefaultTextures;
}

#endif // WITH_EDITORONLY_DATA

bool UMaterialInterface::IsUsingNewHLSLGenerator() const
{
	return GetTranslatorProfile() != EMaterialTranslatorProfile::Legacy;
}

EMaterialTranslatorProfile UMaterialInterface::GetTranslatorProfile() const
{
	if (const UMaterial* BaseMaterial = GetMaterial_Concurrent())
	{
		const EMaterialTranslatorProfile Profile = UE::MaterialInterface::Private::ResolveTranslatorProfile(BaseMaterial->bMaterialTranslatorProfileOverridden, BaseMaterial->MaterialTranslatorProfile);

		// Loaded materials saved on Legacy translate as Compatibility when Legacy is disallowed. The saved setting is left as is,
		// and materials made in code keep Legacy, so tests can still force the legacy translator.
		if (Profile == EMaterialTranslatorProfile::Legacy && BaseMaterial->HasAnyFlags(RF_WasLoaded) && !IsLegacyMaterialTranslatorAllowed())
		{
			return EMaterialTranslatorProfile::Compatibility;
		}
		return Profile;
	}
	return GetDefaultMaterialTranslatorProfile();
}

const FSubstrateCompilationConfig& UMaterialInterface::GetSubstrateCompilationConfig() const
{
	const UMaterial* BaseMaterial = GetMaterial_Concurrent();
	static FSubstrateCompilationConfig DefaultFSubstrateCompilationConfig = FSubstrateCompilationConfig();
	return BaseMaterial ? BaseMaterial->SubstrateCompilationConfig : DefaultFSubstrateCompilationConfig;
}

void UMaterialInterface::SetSubstrateCompilationConfig(FSubstrateCompilationConfig& SubstrateCompilationConfig)
{
	UMaterial* BaseMaterial = GetMaterial();
	if (BaseMaterial)
	{
		BaseMaterial->SubstrateCompilationConfig = SubstrateCompilationConfig;
	}
}

void UMaterialInterface::GetQualityLevelUsage(TArray<bool, TInlineAllocator<EMaterialQualityLevel::Num> >& OutQualityLevelsUsed, EShaderPlatform ShaderPlatform, bool bCooking)
{
	OutQualityLevelsUsed = GetCachedExpressionData().QualityLevelsUsed;
	if (OutQualityLevelsUsed.Num() == 0)
	{
		OutQualityLevelsUsed.AddDefaulted(EMaterialQualityLevel::Num);
	}
	if (ShaderPlatform != SP_NumPlatforms)
	{
		UMaterialShaderQualitySettings* ShaderQualitySettings = UMaterialShaderQualitySettings::Get();
		if (const UShaderPlatformQualitySettings* MaterialQualitySettings = ShaderQualitySettings ? ShaderQualitySettings->GetShaderPlatformQualitySettings(ShaderPlatform) : nullptr)
		{
			for (int32 Quality = 0; Quality < EMaterialQualityLevel::Num; ++Quality)
			{
				const FMaterialQualityOverrides& QualityOverrides = MaterialQualitySettings->GetQualityOverrides((EMaterialQualityLevel::Type)Quality);
				if (bCooking && QualityOverrides.bDiscardQualityDuringCook)
				{
					OutQualityLevelsUsed[Quality] = false;
				}
				else if (QualityOverrides.bEnableOverride &&
					QualityOverrides.HasAnyOverridesSet() &&
					QualityOverrides.CanOverride(ShaderPlatform))
				{
					OutQualityLevelsUsed[Quality] = true;
				}
			}
		}
	}

#if WITH_EDITOR
	// if we specified -CacheMaterialQuality= on the cmd line we should only cook that quality.
	static const int32 MaterialQualityLevel = GetCmdLineMaterialQualityToCache();
	if (MaterialQualityLevel != INDEX_NONE)
	{
		// the format is only valid if it is a desired format for this platform.
		if (OutQualityLevelsUsed.IsValidIndex(MaterialQualityLevel))
		{
			// only cache the format specified on the command line.
			OutQualityLevelsUsed.SetNumZeroed(OutQualityLevelsUsed.Num());
			OutQualityLevelsUsed[MaterialQualityLevel] = true;
		}
	}
#endif
}

TArrayView<const TObjectPtr<UObject>> UMaterialInterface::GetReferencedTextures() const
{
#if WITH_EDITORONLY_DATA
	return GetDefaultTextures();
#else
	return ReferencedDefaultTextures;
#endif
}

TConstArrayView<TObjectPtr<UTextureCollection>> UMaterialInterface::GetReferencedTextureCollections() const
{
	return GetCachedExpressionData().ReferencedTextureCollections;
}

#if WITH_EDITOR
void UMaterialInterface::GetReferencedTexturesAndOverrides(TSet<const UTexture*>& InOutTextures) const
{
	const TArray<TObjectPtr<UObject>> Textures = GetDefaultTextures();
	for (UObject* UsedObject : Textures)
	{
		if (const UTexture* UsedTexture = Cast<UTexture>(UsedObject))
		{
			InOutTextures.Add(UsedTexture);
		}
	}
}
#endif // WITH_EDITOR

// Deprecated in 5.7
void UMaterialInterface::GetUsedTexturesAndIndices(TArray<UTexture*>& OutTextures, TArray< TArray<int32> >& OutIndices, EMaterialQualityLevel::Type QualityLevel, ERHIFeatureLevel::Type FeatureLevel) const
{
	GetUsedTexturesAndIndices(OutTextures, OutIndices, QualityLevel, GetFeatureLevelShaderPlatform_Checked(FeatureLevel));
}

void UMaterialInterface::GetUsedTexturesAndIndices(TArray<UTexture*>& OutTextures, TArray< TArray<int32> >& OutIndices, EMaterialQualityLevel::Type QualityLevel, EShaderPlatform InShaderPlatform) const
{
	GetUsedTextures(OutTextures, QualityLevel, InShaderPlatform);
	OutIndices.AddDefaulted(OutTextures.Num());
}

void UMaterialInterface::GetTextureExpressionValues(const FMaterialResource* MaterialResource, TArray<UTexture*>& OutTextures, TArray<TArray<int32>>* OutIndices, bool bIncludeTextureCollections, bool bAllowOverrides) const
{
	check(MaterialResource);
	const FMaterialUniformView UniformExpressions = MaterialResource->GetUniforms();

	// Pre-allocate array
	if (OutIndices) 
	{
		uint32 NumTextures = 0u;
		for (uint32 TypeIndex = 0u; TypeIndex < NumMaterialTextureParameterTypes; ++TypeIndex)
		{
			NumTextures += UniformExpressions.GetNumTextures((EMaterialTextureParameterType)TypeIndex);
		}
		OutIndices->Empty(NumTextures);
	}

	for (int32 TypeIndex = 0; TypeIndex < NumMaterialTextureParameterTypes; ++TypeIndex)
	{
		// Iterate over each of the material's texture expressions.
		for (int32 TextureIndex = 0; TextureIndex < UniformExpressions.GetNumTextures((EMaterialTextureParameterType)TypeIndex); TextureIndex++)
		{
			// Evaluate the expression in terms of this material instance.
			UTexture* Texture = nullptr;
			UniformExpressions.GetGameThreadTextureValue((EMaterialTextureParameterType)TypeIndex, TextureIndex, this, *MaterialResource, Texture, bAllowOverrides);

			if (Texture)
			{
				const int32 InsertIndex = OutTextures.AddUnique(Texture);

				if (OutIndices)
				{
					if (InsertIndex >= OutIndices->Num())
					{
						OutIndices->AddDefaulted(InsertIndex - OutIndices->Num() + 1);
					}

					const FMaterialTextureParameterInfo& Parameter = UniformExpressions.GetTextureParameter((EMaterialTextureParameterType)TypeIndex, TextureIndex);
					(*OutIndices)[InsertIndex].Add(Parameter.TextureIndex);
				}
			}
		}
	}

	if (bIncludeTextureCollections)
	{
		checkf(OutIndices == nullptr, TEXT("Texture Collections don't work with Texture Indices."));

		for (int32 TextureCollectionIndex = 0; TextureCollectionIndex < UniformExpressions.GetNumTextureCollections(); TextureCollectionIndex++)
		{
			UTextureCollection* TextureCollection = nullptr;
			UniformExpressions.GetGameThreadTextureCollectionValue(TextureCollectionIndex, this, *MaterialResource, TextureCollection);

			if (TextureCollection)
			{
				for (UTexture* Texture : TextureCollection->Textures)
				{
					if (Texture)
					{
						OutTextures.AddUnique(Texture);
					}
				}
			}
		}
	}
}

TArray<const FMaterialResource*, TInlineAllocator<4>> UMaterialInterface::GetMaterialResources(const UMaterialInterface* InMaterial, const FInt32Range InQualityLevelRange, const FInt32Range InShaderPlatformRange)
{
	TArray<const FMaterialResource*, TInlineAllocator<4>> MatchedResources;
	// Parse all relevant quality and feature levels.
	for (int32 QualityLevelIndex = InQualityLevelRange.GetLowerBoundValue(); QualityLevelIndex <= InQualityLevelRange.GetUpperBoundValue(); ++QualityLevelIndex)
	{
		for (int32 ShaderPlatformIndex = InShaderPlatformRange.GetLowerBoundValue(); ShaderPlatformIndex <= InShaderPlatformRange.GetUpperBoundValue(); ++ShaderPlatformIndex)
		{
			if (!FDataDrivenShaderPlatformInfo::IsValid((EShaderPlatform)ShaderPlatformIndex))
			{
				continue;
			}

			const FMaterialResource* CurrentResource = InMaterial->GetMaterialResource((EShaderPlatform)ShaderPlatformIndex, (EMaterialQualityLevel::Type)QualityLevelIndex);
			if (CurrentResource)
			{
				MatchedResources.AddUnique(CurrentResource);
			}
		}
	}

	return MatchedResources;
}

#if WITH_EDITORONLY_DATA
bool UMaterialInterface::GetStaticSwitchParameterValue(const FHashedMaterialParameterInfo& ParameterInfo, bool& OutValue, FGuid& OutExpressionGuid, bool bOveriddenOnly /*= false*/) const
{
	FMaterialParameterMetadata Result;
	if (GetParameterValue(EMaterialParameterType::StaticSwitch, ParameterInfo, Result, MakeParameterValueFlags(bOveriddenOnly)))
	{
		OutExpressionGuid = Result.ExpressionGuid;
		OutValue = Result.Value.AsStaticSwitch();
		return true;
	}
	return false;
}

bool UMaterialInterface::GetStaticComponentMaskParameterValue(const FHashedMaterialParameterInfo& ParameterInfo, bool& R, bool& G, bool& B, bool& A, FGuid& OutExpressionGuid, bool bOveriddenOnly /*= false*/) const
{
	FMaterialParameterMetadata Result;
	if (GetParameterValue(EMaterialParameterType::StaticComponentMask, ParameterInfo, Result, MakeParameterValueFlags(bOveriddenOnly)))
	{
		OutExpressionGuid = Result.ExpressionGuid;
		R = Result.Value.Bool[0];
		G = Result.Value.Bool[1];
		B = Result.Value.Bool[2];
		A = Result.Value.Bool[3];
		return true;
	}
	return false;
}
#endif // WITH_EDITORONLY_DATA

// Deprecated in 5.7
bool UMaterialInterface::IsUsingWorldPositionOffset_Concurrent(ERHIFeatureLevel::Type InFeatureLevel) const
{
	return IsUsingWorldPositionOffset_Concurrent(GetFeatureLevelShaderPlatform_Checked(InFeatureLevel));
}

bool UMaterialInterface::IsUsingWorldPositionOffset_Concurrent(EShaderPlatform InShaderPlatform) const
{
#if !WITH_EDITOR
	if (const FCachedMaterialRelevance* Cached = CachedMaterialRelevance.TryGet())
	{
		return Cached->Relevance.bUsesWorldPositionOffset;
	}
#endif
	if (const UMaterial* Material = GetMaterial_Concurrent())
	{
		const FMaterialResource* MaterialResource = GetMaterialResource(InShaderPlatform);
		if (!MaterialResource || !MaterialResource->GetMaterial())
		{
			MaterialResource = Material->GetMaterialResource(InShaderPlatform);
		}
		if (MaterialResource)
		{
			const FMaterialShaderMap* ShaderMap = MaterialResource->GetShaderMapForCurrentThread();
			return ShaderMap && ShaderMap->UsesWorldPositionOffset();
		}
	}
	return false;
}

bool UMaterialInterface::IsUsingMotionVectorWorldOffset_Concurrent(EShaderPlatform InShaderPlatform) const
{
#if !WITH_EDITOR
	if (const FCachedMaterialRelevance* Cached = CachedMaterialRelevance.TryGet())
	{
		return Cached->bUsesMotionVectorWorldOffset;
	}
#endif
	if (const UMaterial* Material = GetMaterial_Concurrent())
	{
		const FMaterialResource* MaterialResource = GetMaterialResource(InShaderPlatform);
		if (!MaterialResource || !MaterialResource->GetMaterial())
		{
			MaterialResource = Material->GetMaterialResource(InShaderPlatform);
		}
		if (MaterialResource)
		{
			const FMaterialShaderMap* ShaderMap = MaterialResource->GetShaderMapForCurrentThread();
			return ShaderMap && ShaderMap->UsesMotionVectorWorldOffset();
		}
	}
	return false;
}

bool UMaterialInterface::IsUsingTemporalResponsiveness_Concurrent(EShaderPlatform InShaderPlatform) const
{
#if !WITH_EDITOR
	if (const FCachedMaterialRelevance* Cached = CachedMaterialRelevance.TryGet())
	{
		return Cached->bUsesTemporalResponsiveness;
	}
#endif
	if (const UMaterial* Material = GetMaterial_Concurrent())
	{
		const FMaterialResource* MaterialResource = GetMaterialResource(InShaderPlatform);
		if (!MaterialResource || !MaterialResource->GetMaterial())
		{
			MaterialResource = Material->GetMaterialResource(InShaderPlatform);
		}
		if (MaterialResource)
		{
			const FMaterialShaderMap* ShaderMap = MaterialResource->GetShaderMapForCurrentThread();
			return ShaderMap && ShaderMap->UsesTemporalResponsiveness();
		}
	}
	return false;
}


// Deprecated 5.7
FMaterialRelevance UMaterialInterface::GetRelevance_Internal(const UMaterial* Material, ERHIFeatureLevel::Type InFeatureLevel) const
{
	return GetRelevance_Internal(Material, GetFeatureLevelShaderPlatform_Checked(InFeatureLevel));
}

FMaterialRelevance UMaterialInterface::GetRelevance_Internal(const UMaterial* Material, EShaderPlatform InShaderPlatform) const
{
	if (!Material)
	{
		return FMaterialRelevance();
	}

	const FMaterialResource* MaterialResource = GetMaterialResource(InShaderPlatform);

	// If material is invalid e.g. unparented instance, fallback to the passed in material
	bool bIsValidMaterialResource = (MaterialResource != nullptr) && (MaterialResource->GetMaterial() != nullptr);
	if (!bIsValidMaterialResource && (Material != nullptr))
	{
		MaterialResource = Material->GetMaterialResource(InShaderPlatform);
	}

	if (MaterialResource == nullptr)
	{
		return FMaterialRelevance();
	}

	const bool bIsMobile = IsMobilePlatform(InShaderPlatform);
	const bool bUsesSingleLayerWaterMaterial = MaterialResource->GetShadingModels().HasShadingModel(MSM_SingleLayerWater);
	const bool bIsSinglePassWaterTranslucent = bIsMobile && bUsesSingleLayerWaterMaterial && IsUsingSingleLayerWaterFallback(InShaderPlatform);

	// This runs on the game thread and on parallel rendering thread tasks, so take the shader map that
	// belongs to the caller and read every shader map derived field below from that one snapshot.
	const FMaterialShaderMap* ShaderMap = MaterialResource->GetShaderMapForCurrentThread();

	static const TArray<EMaterialShadingModel> AnisoShadingModels = { MSM_DefaultLit, MSM_ClearCoat };
	const bool bIsSubstrateToon = ShaderMap && MaterialResource->GetShadingModels().HasShadingModel(MSM_Strata) && EnumHasAnyFlags(ShaderMap->GetSubstrateMaterialBsdfFeatures(), ESubstrateBsdfFeature::Toon);
	const bool bMayUseAnisotropy = MaterialResource->GetShadingModels().HasAnyShadingModel(AnisoShadingModels) || bIsSubstrateToon;

	const EBlendMode BlendMode = (EBlendMode)GetBlendMode();
	const bool bIsTranslucent = IsTranslucentBlendMode(BlendMode) || bIsSinglePassWaterTranslucent; // We want meshes with water materials to be scheduled for translucent pass on mobile.

	EMaterialDomain Domain = (EMaterialDomain)MaterialResource->GetMaterialDomain();
	bool bDecal = (Domain == MD_DeferredDecal);

	// Determine the material's view relevance.
	FMaterialRelevance MaterialRelevance;

	MaterialRelevance.ShadingModelMask = GetShadingModels().GetShadingModelField();

	MaterialRelevance.bDecal = bDecal;

	// Check whether the material can be drawn in the separate translucency pass as per FMaterialResource::IsTranslucencyAfterDOFEnabled and IsMobileSeparateTranslucencyEnabled
	EMaterialTranslucencyPass TranslucencyPass = MTP_BeforeDOF;
	const bool bSupportsSeparateTranslucency = Material->MaterialDomain != MD_UI && Material->MaterialDomain != MD_DeferredDecal;
	if (bIsTranslucent && bSupportsSeparateTranslucency)
	{
		if (bIsMobile)
		{
			if (Material->bEnableMobileSeparateTranslucency)
			{
				TranslucencyPass = MTP_AfterDOF;
			}
		}
		else
		{
			TranslucencyPass = Material->TranslucencyPass;
		}
	}			

	// If dual blending is supported, and we are rendering post-DOF translucency, then we also need to render a second pass to the modulation buffer.
	// The modulation buffer can also be used for regular modulation shaders after DoF.
	const bool bMaterialSeparateModulation = MaterialResource->IsDualBlendingEnabled() || IsModulateBlendMode(BlendMode);

	// Encode Substrate BSDF into a mask where each bit correspond to a number of BSDF (1-8).
	// Both of these floor at 1 with or without a shader map, so they stay outside the block below.
	const uint8 SubstrateBSDFCount = FMath::Max(ShaderMap ? ShaderMap->GetSubstrateClosureCount() : uint8(0u), uint8(1u));
	const uint8 SubstrateBSDFCountMask = 1u << uint8(FMath::Min(SubstrateBSDFCount - 1, 8));
	const uint8 SubstrateUintPerPixel = FMath::Max(ShaderMap ? ShaderMap->GetSubstrateUintPerPixel() : uint8(0u), uint8(1u));

	MaterialRelevance.bOpaque = !bIsTranslucent;
	MaterialRelevance.bMasked = IsMasked();
	MaterialRelevance.bDistortion = MaterialResource->IsDistorted();
	MaterialRelevance.bHairStrands = IsCompatibleWithHairStrands(MaterialResource, FDataDrivenShaderPlatformInfo::GetMaxFeatureLevel(InShaderPlatform));
	MaterialRelevance.bTwoSided = MaterialResource->IsTwoSided();
	MaterialRelevance.bSeparateTranslucency = bIsTranslucent && (TranslucencyPass == MTP_AfterDOF);
	MaterialRelevance.bTranslucencyModulate = bMaterialSeparateModulation;
	MaterialRelevance.bPostMotionBlurTranslucency = (TranslucencyPass == MTP_AfterMotionBlur);
	MaterialRelevance.bNormalTranslucency = bIsTranslucent && (TranslucencyPass == MTP_BeforeDOF);
	MaterialRelevance.bDisableDepthTest = bIsTranslucent && Material->bDisableDepthTest;
	MaterialRelevance.bOutputsTranslucentVelocity = MaterialResource->IsTranslucencyWritingVelocity();
	ETranslucencyLightingMode TranslucencyLightingMode = MaterialResource->GetTranslucencyLightingMode();
	MaterialRelevance.bTranslucentSurfaceLighting = bIsTranslucent && (TranslucencyLightingMode == TLM_SurfacePerPixelLighting || TranslucencyLightingMode == TLM_Surface);
	MaterialRelevance.bHasVolumeMaterialDomain = MaterialResource->IsVolumetricPrimitive();
	MaterialRelevance.bUsesSkyMaterial = Material->bIsSky;
	MaterialRelevance.bUsesSingleLayerWaterMaterial = (bUsesSingleLayerWaterMaterial && !bIsSinglePassWaterTranslucent);
	MaterialRelevance.bUsesCustomizedUVs = MaterialResource->GetNumCustomizedUVs() > 0;
	MaterialRelevance.SubstrateClosureCountMask = SubstrateBSDFCountMask;
	MaterialRelevance.SubstrateUintPerPixel = SubstrateUintPerPixel;
	MaterialRelevance.bSamplesMaterialCache = MaterialResource->SamplesMaterialCache();
	MaterialRelevance.bHasMaterialCacheOutput = MaterialResource->HasMaterialCacheOutput();
	MaterialRelevance.bUsesFirstPersonInterpolation = MaterialResource->HasFirstPersonOutput();

	// Everything below comes from the shader map. FMaterialRelevance zeroes itself on construction, so
	// each field keeps its default when this thread has no shader map yet.
	if (ShaderMap)
	{
		MaterialRelevance.bUsesSceneColorCopy = bIsTranslucent && ShaderMap->RequiresSceneColorCopy();
		MaterialRelevance.bUsesGlobalDistanceField = ShaderMap->UsesGlobalDistanceField();
		MaterialRelevance.bUsesWorldPositionOffset = ShaderMap->UsesWorldPositionOffset();
		MaterialRelevance.bUsesDisplacement = ShaderMap->UsesDisplacement();
		MaterialRelevance.bUsesPixelDepthOffset = ShaderMap->UsesPixelDepthOffset();
		MaterialRelevance.bUsesSceneDepth = ShaderMap->UsesSceneDepthLookup();
		MaterialRelevance.bUsesDistanceCullFade = ShaderMap->UsesDistanceCullFade();
		MaterialRelevance.bUsesVertexInterpolator = ShaderMap->UsesVertexInterpolator();
		MaterialRelevance.bIsLightFunctionAtlasCompatible = ShaderMap->IsLightFunctionAtlasCompatible();

		// Materials writing their anisotropy data directly from the base pass support anisotropy with any shading models.
		// This flag is also used to enable anisotropic lighting for views.
		const bool bShaderMapUsesAnisotropy = ShaderMap->UsesAnisotropy() || EnumHasAnyFlags(ShaderMap->GetSubstrateMaterialBsdfFeatures(), ESubstrateBsdfFeature::Anisotropy);
		const bool bWritesAnisotropyFromBasePass = FMaterial::MaterialWritesAnisotropyUAVFromBasePass(InShaderPlatform, MaterialResource->IsSubstrateMaterial(), bShaderMapUsesAnisotropy, MaterialResource->GetShadingModels());
		MaterialRelevance.bUsesAnisotropy = bShaderMapUsesAnisotropy && (bMayUseAnisotropy || bWritesAnisotropyFromBasePass);

		MaterialRelevance.CustomDepthStencilUsageMask =
			  (ShaderMap->UsesSceneTexture(PPI_CustomDepth) ? 1 << 0 : 0)
			| (ShaderMap->UsesSceneTexture(PPI_CustomStencil) ? 1 << 1 : 0);

		MaterialRelevance.SubstrateTileTypeMask = GetSubstrateTileTypeAsUint8(ShaderMap->GetSubstrateTileType());
	}

	return MaterialRelevance;
}

FMaterialParameterInfo UMaterialInterface::GetParameterInfo(EMaterialParameterAssociation Association, FName ParameterName, UMaterialFunctionInterface* LayerFunction) const
{
	int32 Index = INDEX_NONE;
	if (Association != GlobalParameter)
	{
		if (LayerFunction)
		{
			FMaterialLayersFunctions MaterialLayers;
			if (GetMaterialLayers(MaterialLayers))
			{
				if (Association == BlendParameter) Index = MaterialLayers.Blends.Find(LayerFunction);
				else if (Association == LayerParameter) Index = MaterialLayers.Layers.Find(LayerFunction);
			}
		}
		if (Index == INDEX_NONE)
		{
			return FMaterialParameterInfo();
		}
	}

	return FMaterialParameterInfo(ParameterName, Association, Index);
}

// Deprecated in 5.7
FMaterialRelevance UMaterialInterface::GetRelevance(ERHIFeatureLevel::Type InFeatureLevel) const
{
	return GetRelevance(GetFeatureLevelShaderPlatform_Checked(InFeatureLevel));
}

FMaterialRelevance UMaterialInterface::GetRelevance(EShaderPlatform InShaderPlatform) const
{
#if !WITH_EDITOR
	if (const FCachedMaterialRelevance* Cached = CachedMaterialRelevance.TryGet())
	{
		return Cached->Relevance;
	}
#endif
	// Find the interface's concrete material.
	const UMaterial* Material = GetMaterial();
	return GetRelevance_Internal(Material, InShaderPlatform);
}

// Deprecated in 5.7
FMaterialRelevance UMaterialInterface::GetRelevance_Concurrent(ERHIFeatureLevel::Type InFeatureLevel) const
{
	return GetRelevance_Concurrent(GetFeatureLevelShaderPlatform_Checked(InFeatureLevel));
}

FMaterialRelevance UMaterialInterface::GetRelevance_Concurrent(EShaderPlatform InShaderPlatform) const
{
#if !WITH_EDITOR
	if (const FCachedMaterialRelevance* Cached = CachedMaterialRelevance.TryGet())
	{
		return Cached->Relevance;
	}
#endif
	// Find the interface's concrete material.
	const UMaterial* Material = GetMaterial_Concurrent();
	return GetRelevance_Internal(Material, InShaderPlatform);
}

#if !WITH_EDITOR
void UMaterialInterface::WarmRelevanceCache(EShaderPlatform InShaderPlatform)
{
	if (!CachedMaterialRelevance.TryGet())
	{
		check(IsInGameThread());
		FCachedMaterialRelevance Cache;
		Cache.Relevance = GetRelevance_Concurrent(InShaderPlatform);
		Cache.bUsesMotionVectorWorldOffset = IsUsingMotionVectorWorldOffset_Concurrent(InShaderPlatform);
		Cache.bUsesTemporalResponsiveness = IsUsingTemporalResponsiveness_Concurrent(InShaderPlatform);
		CachedMaterialRelevance.Set(Cache);
	}
}
#endif // !WITH_EDITOR

int32 UMaterialInterface::GetWidth() const
{
	return ME_PREV_THUMBNAIL_SZ+(ME_STD_BORDER*2);
}

int32 UMaterialInterface::GetHeight() const
{
	return ME_PREV_THUMBNAIL_SZ+ME_CAPTION_HEIGHT+(ME_STD_BORDER*2);
}


void UMaterialInterface::SetForceMipLevelsToBeResident( bool OverrideForceMiplevelsToBeResident, bool bForceMiplevelsToBeResidentValue, float ForceDuration, int32 CinematicTextureGroups, bool bFastResponse )
{
	TArray<UTexture*> Textures;
	
	GetUsedTextures(Textures, GetCurrentMaterialQualityLevelChecked());
	
#if WITH_EDITOR
	UTexture::GetHost()->FinishCompilation(Textures);
#endif

	for ( int32 TextureIndex=0; TextureIndex < Textures.Num(); ++TextureIndex )
	{
		UTexture2D* Texture = Cast<UTexture2D>(Textures[TextureIndex]);
		if ( Texture )
		{
			Texture->SetForceMipLevelsToBeResident( ForceDuration, CinematicTextureGroups );
			if (OverrideForceMiplevelsToBeResident)
			{
				Texture->bForceMiplevelsToBeResident = bForceMiplevelsToBeResidentValue;
			}

			if (bFastResponse && (ForceDuration > 0.f || Texture->bForceMiplevelsToBeResident))
			{
				static IConsoleVariable* CVarAllowFastForceResident = IConsoleManager::Get().FindConsoleVariable(TEXT("r.Streaming.AllowFastForceResident"));

				Texture->bIgnoreStreamingMipBias = CVarAllowFastForceResident && CVarAllowFastForceResident->GetInt();
				if (Texture->IsStreamable())
				{
					Texture->FastForceFullyResident();
				}
			}
		}
	}
}

void UMaterialInterface::RecacheAllMaterialUniformExpressions(bool bRecreateUniformBuffer)
{
	// For each interface, recache its uniform parameters
	for (TObjectIterator<UMaterialInterface> It(/*AdditionalExclusionFlags = */RF_ClassDefaultObject, /*InInternalExclusionFlags = */EInternalObjectFlags::Garbage); It; ++It)
	{
		It->RecacheUniformExpressions(bRecreateUniformBuffer);
	}
}

bool UMaterialInterface::IsReadyForFinishDestroy()
{
	bool bIsReady = Super::IsReadyForFinishDestroy();
	bIsReady = bIsReady && ParentRefFence.IsFenceComplete(); 
#if WITH_EDITOR
	bIsReady = bIsReady && UE::MaterialInterface::Private::AreShaderMapUpdatesComplete();
#endif
	return bIsReady;
}

void UMaterialInterface::BeginDestroy()
{
	ParentRefFence.BeginFence();
	Super::BeginDestroy();
}

void UMaterialInterface::FinishDestroy()
{
	CachedExpressionData.Reset();
	Super::FinishDestroy();
}

void UMaterialInterface::AddReferencedObjects(UObject* InThis, FReferenceCollector& Collector)
{
	UMaterialInterface* This = CastChecked<UMaterialInterface>(InThis);
	if (This->CachedExpressionData)
	{
		This->CachedExpressionData->AddReferencedObjects(Collector);
	}

	{
		// Snapshot the TSharedPtr under the read lock and release the lock before invoking the
		// collector. The TSharedPtr keeps the cache alive past lock release, and writers
		// (CacheTexturesSamplingInfo) don't have to wait on the per-texture collector callbacks.
		TSharedPtr<FMaterialCachedTexturesSamplingInfo> CachedSnapshot;
		{
			UE::TReadScopeLock<FCacheRWLock> ReadLock(This->CachedTexturesSamplingInfoLock);
			CachedSnapshot = This->CachedTexturesSamplingInfo;
		}
		if (CachedSnapshot)
		{
			CachedSnapshot->AddReferencedObjects(Collector);
		}
	}

	Super::AddReferencedObjects(This, Collector);
}

void FMaterialCachedTexturesSamplingInfo::AddReferencedObjects(FReferenceCollector& Collector)
{
	for (FTextureSamplingInfo& Info : TextureSamplingInfos)
	{
		Collector.AddReferencedObject(Info.Texture);
	}
}

void UMaterialInterface::PostDuplicate(bool bDuplicateForPIE)
{
	Super::PostDuplicate(bDuplicateForPIE);

	SetLightingGuid();

#if WITH_EDITORONLY_DATA
	// If this MI references its editor only data, make sure it has the correct name, or the editor
	// won't run properly when running on cooked data.
	FString EditorOnlyDataName = UE::Materials::GetEditorOnlyDataName(*GetName());
	SafeRenameEditorOnlyData(this, EditorOnlyDataName, false);
#endif // WITH_EDITORONLY_DATA
}

#if WITH_EDITOR
void UMaterialInterface::PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent)
{
	// flush the lighting guid on all changes
	SetLightingGuid();

	LightmassSettings.EmissiveBoost = FMath::Max(LightmassSettings.EmissiveBoost, 0.0f);
	LightmassSettings.DiffuseBoost = FMath::Max(LightmassSettings.DiffuseBoost, 0.0f);
	LightmassSettings.ExportResolutionScale = FMath::Clamp(LightmassSettings.ExportResolutionScale, 0.0f, 16.0f);

	for (UAssetUserData* Datum : AssetUserData)
	{
		if (Datum != nullptr)
		{
			Datum->PostEditChangeOwner(PropertyChangedEvent);
		}
	}

	Super::PostEditChangeProperty(PropertyChangedEvent);
}

namespace MaterialPrivate
{
	static const FName NAME_HasSceneColor("HasSceneColor");
	static const FName NAME_HasPerInstanceRandom("HasPerInstanceRandom");
	static const FName NAME_HasPerInstanceCustomData("HasPerInstanceCustomData");
	static const FName NAME_HasVertexInterpolator("HasVertexInterpolator");
}

void UMaterialInterface::GetAssetRegistryTagMetadata(TMap<FName, FAssetRegistryTagMetadata>& OutMetadata) const
{
	Super::GetAssetRegistryTagMetadata(OutMetadata);

	OutMetadata.Add(
		MaterialPrivate::NAME_HasSceneColor,
		FAssetRegistryTagMetadata()
		.SetDisplayName(LOCTEXT("HasSceneColor", "Has Scene Color"))
	);

	OutMetadata.Add(
		MaterialPrivate::NAME_HasPerInstanceRandom,
		FAssetRegistryTagMetadata()
		.SetDisplayName(LOCTEXT("HasPerInstanceRandom", "Has Per Instance Random"))
	);

	OutMetadata.Add(
		MaterialPrivate::NAME_HasPerInstanceCustomData,
		FAssetRegistryTagMetadata()
		.SetDisplayName(LOCTEXT("HasPerInstanceCustomData", "Has Per Instance Custom Data"))
	);

	OutMetadata.Add(
		MaterialPrivate::NAME_HasVertexInterpolator,
		FAssetRegistryTagMetadata()
		.SetDisplayName(LOCTEXT("HasVertexInterpolator", "Has Vertex Interpolator"))
	);
}

void UMaterialInterface::GetAssetRegistryTags(FAssetRegistryTagsContext Context) const
{
	FString AssetImportDataJson;
	if (GetPartial<FMaterialInterfaceExtension>().GetAssetImportDataJson(AssetImportDataJson))
	{
		Context.AddTag(FAssetRegistryTag(SourceFileTagName(), MoveTemp(AssetImportDataJson), FAssetRegistryTag::TT_Hidden));
	}

	{
		const FMaterialCachedExpressionData& CachedData = GetCachedExpressionData();
		Context.AddTag(FAssetRegistryTag(MaterialPrivate::NAME_HasSceneColor, CachedData.bHasSceneColor ? TEXT("True") : TEXT("False"), FAssetRegistryTag::TT_Alphabetical));
		Context.AddTag(FAssetRegistryTag(MaterialPrivate::NAME_HasPerInstanceRandom, CachedData.bHasPerInstanceRandom ? TEXT("True") : TEXT("False"), FAssetRegistryTag::TT_Alphabetical));
		Context.AddTag(FAssetRegistryTag(MaterialPrivate::NAME_HasPerInstanceCustomData, CachedData.bHasPerInstanceCustomData ? TEXT("True") : TEXT("False"), FAssetRegistryTag::TT_Alphabetical));
		Context.AddTag(FAssetRegistryTag(MaterialPrivate::NAME_HasVertexInterpolator, CachedData.bHasVertexInterpolator ? TEXT("True") : TEXT("False"), FAssetRegistryTag::TT_Alphabetical));
	}

	Super::GetAssetRegistryTags(Context);
}
#endif // WITH_EDITOR

#if WITH_EDITOR
void UMaterialInterface::AppendToClassSchema(FAppendToClassSchemaContext& Context)
{
	Super::AppendToClassSchema(Context);

	UE::Materials::GetMaterialCookHost().HashMaterialStaticClassDependenciesForCook(Context);

	const bool bStripUnusedDefaultTextures = ShouldStripUnusedDefaultTextures();
	const uint8 Byte = bStripUnusedDefaultTextures ? 1 : 0;
	Context.Update(&Byte, sizeof(Byte));

	// Commandline arguments that select the shader maps saved inline in material packages
	static constexpr FStringView MaterialCommandLineArguments[] =
	{
		TEXTVIEW("CacheShaderFormat"),
		TEXTVIEW("CacheMaterialQuality"),
	};
	const FString StrippedCommandLine = UE::Cook::GetStrippedCommandLine(FCommandLine::Get(), MaterialCommandLineArguments);
	Context.Update(*StrippedCommandLine, StrippedCommandLine.NumBytesWithoutNull());
}
#endif

#if WITH_EDITORONLY_DATA
FGuid UMaterialInterface::GetLightingGuid() const
{
	return GetPartial<FMaterialInterfaceExtension>().GetBuildLightingGuid();
}

void UMaterialInterface::SetLightingGuid()
{
	GetPartial<FMaterialInterfaceExtension>().SetBuildLightingGuid(FGuid::NewGuid());
}

void UMaterialInterface::SetLightingGuid(const FGuid& InLightingGuid)
{
	GetPartial<FMaterialInterfaceExtension>().SetBuildLightingGuid(InLightingGuid);
}
#endif // WITH_EDITORONLY_DATA

void UMaterialInterface::GetLightingGuidChain(bool bIncludeTextures, TArray<FGuid>& OutGuids) const
{
	const FMaterialCachedExpressionData& CachedData = GetCachedExpressionData();
	CachedData.AppendReferencedFunctionIdsTo(OutGuids);
	CachedData.AppendReferencedParameterCollectionIdsTo(OutGuids);

#if WITH_EDITORONLY_DATA
	OutGuids.Add(GetPartial<FMaterialInterfaceExtension>().GetBuildLightingGuid());
#endif // WITH_EDITORONLY_DATA
}

#if WITH_EDITOR
uint32 UMaterialInterface::ComputeAllStateCRC() const
{
	uint32 CRC = 0xffffffff;

	const FMaterialCachedExpressionData& CachedData = GetCachedExpressionData();

	// use the precalculated CRC for the function info state ids (faster, as there can be thousands of these)
	CRC = FCrc::TypeCrc32(CachedData.FunctionInfosStateCRC, CRC);

	// mix in the parameter collection info state ids
	for (const FMaterialParameterCollectionInfo& CollectionInfo : CachedData.ParameterCollectionInfos)
	{
		CRC = FCrc::TypeCrc32(CollectionInfo.StateId, CRC);
	}

	return CRC;
}
#endif // WITH_EDITOR

bool UMaterialInterface::GetVectorParameterValue(const FHashedMaterialParameterInfo& ParameterInfo, FLinearColor& OutValue, bool bOveriddenOnly) const
{
	FMaterialParameterMetadata Result;
	if (GetParameterValue(EMaterialParameterType::Vector, ParameterInfo, Result, MakeParameterValueFlags(bOveriddenOnly)))
	{
		OutValue = Result.Value.AsLinearColor();
		return true;
	}
	return false;
}

bool UMaterialInterface::GetDoubleVectorParameterValue(const FHashedMaterialParameterInfo& ParameterInfo, FVector4d& OutValue, bool bOveriddenOnly) const
{
	FMaterialParameterMetadata Result;
	if (GetParameterValue(EMaterialParameterType::DoubleVector, ParameterInfo, Result, MakeParameterValueFlags(bOveriddenOnly)))
	{
		OutValue = Result.Value.AsVector4d();
		return true;
	}
	return false;
}

#if WITH_EDITOR
bool UMaterialInterface::IsVectorParameterUsedAsChannelMask(const FHashedMaterialParameterInfo& ParameterInfo, bool& OutValue) const
{
	FMaterialParameterMetadata Result;
	if (GetParameterValue(EMaterialParameterType::Vector, ParameterInfo, Result, EMaterialGetParameterValueFlags::CheckNonOverrides))
	{
		OutValue = Result.bUsedAsChannelMask;
		return true;
	}
	return false;
}

bool UMaterialInterface::GetVectorParameterChannelNames(const FHashedMaterialParameterInfo& ParameterInfo, FParameterChannelNames& OutValue) const
{
	FMaterialParameterMetadata Result;
	if (GetParameterValue(EMaterialParameterType::Vector, ParameterInfo, Result, EMaterialGetParameterValueFlags::CheckNonOverrides))
	{
		OutValue = Result.ChannelNames;
		return true;
	}
	return false;
}

bool UMaterialInterface::IsDoubleVectorParameterUsedAsChannelMask(const FHashedMaterialParameterInfo& ParameterInfo, bool& OutValue) const
{
	FMaterialParameterMetadata Result;
	if (GetParameterValue(EMaterialParameterType::DoubleVector, ParameterInfo, Result, EMaterialGetParameterValueFlags::CheckNonOverrides))
	{
		OutValue = Result.bUsedAsChannelMask;
		return true;
	}
	return false;
}

bool UMaterialInterface::GetDoubleVectorParameterChannelNames(const FHashedMaterialParameterInfo& ParameterInfo, FParameterChannelNames& OutValue) const
{
	FMaterialParameterMetadata Result;
	if (GetParameterValue(EMaterialParameterType::DoubleVector, ParameterInfo, Result, EMaterialGetParameterValueFlags::CheckNonOverrides))
	{
		OutValue = Result.ChannelNames;
		return true;
	}
	return false;
}

bool UMaterialInterface::GetScalarParameterSliderMinMax(const FHashedMaterialParameterInfo& ParameterInfo, float& OutSliderMin, float& OutSliderMax) const
{
	FMaterialParameterMetadata Result;
	if (GetParameterValue(EMaterialParameterType::Scalar, ParameterInfo, Result, EMaterialGetParameterValueFlags::CheckNonOverrides))
	{
		OutSliderMin = Result.ScalarMin;
		OutSliderMax = Result.ScalarMax;
		return true;
	}
	return false;
}
#endif // WITH_EDITOR

bool UMaterialInterface::GetScalarParameterValue(const FHashedMaterialParameterInfo& ParameterInfo, float& OutValue, bool bOveriddenOnly) const
{
	FMaterialParameterMetadata Result;
	if (GetParameterValue(EMaterialParameterType::Scalar, ParameterInfo, Result, MakeParameterValueFlags(bOveriddenOnly)))
	{
		OutValue = Result.Value.AsScalar();
		return true;
	}
	return false;
}

bool UMaterialInterface::GetParameterValue(EMaterialParameterType Type, const FMemoryImageMaterialParameterInfo& ParameterInfo, FMaterialParameterMetadata& OutValue, EMaterialGetParameterValueFlags Flags) const
{
	return false;
}

#if WITH_EDITOR
bool UMaterialInterface::IsScalarParameterUsedAsAtlasPosition(const FHashedMaterialParameterInfo& ParameterInfo, bool& OutValue, TSoftObjectPtr<class UCurveLinearColor>& Curve, TSoftObjectPtr<class UCurveLinearColorAtlas>& Atlas) const
{
	FMaterialParameterMetadata Result;
	if (GetParameterValue(EMaterialParameterType::Scalar, ParameterInfo, Result, EMaterialGetParameterValueFlags::CheckNonOverrides))
	{
		OutValue = Result.bUsedAsAtlasPosition;
		Curve = Result.ScalarCurve;
		Atlas = Result.ScalarAtlas;
		return true;
	}
	return false;
}
#endif // WITH_EDITOR

bool UMaterialInterface::GetTextureParameterValue(const FHashedMaterialParameterInfo& ParameterInfo, UTexture*& OutValue, bool bOveriddenOnly) const
{
	FMaterialParameterMetadata Result;
	if (GetParameterValue(EMaterialParameterType::Texture, ParameterInfo, Result, MakeParameterValueFlags(bOveriddenOnly)))
	{
		OutValue = Result.Value.Texture;
		return true;
	}
	return false;
}

#if WITH_EDITOR
bool UMaterialInterface::GetTextureParameterChannelNames(const FHashedMaterialParameterInfo& ParameterInfo, FParameterChannelNames& OutValue) const
{
	FMaterialParameterMetadata Result;
	if (GetParameterValue(EMaterialParameterType::Texture, ParameterInfo, Result, EMaterialGetParameterValueFlags::CheckNonOverrides))
	{
		OutValue = Result.ChannelNames;
		return true;
	}
	return false;
}
#endif

bool UMaterialInterface::GetParameterDefaultValue(EMaterialParameterType Type, const FMemoryImageMaterialParameterInfo& ParameterInfo, FMaterialParameterMetadata& OutValue) const
{
	return GetParameterValue(Type, ParameterInfo, OutValue, EMaterialGetParameterValueFlags::CheckNonOverrides);
}


bool UMaterialInterface::GetScalarParameterDefaultValue(const FHashedMaterialParameterInfo& ParameterInfo, float& OutValue) const
{
	FMaterialParameterMetadata Result;
	if (GetParameterDefaultValue(EMaterialParameterType::Scalar, ParameterInfo, Result))
	{
		OutValue = Result.Value.AsScalar();
		return true;
	}
	return false;
}

bool UMaterialInterface::GetVectorParameterDefaultValue(const FHashedMaterialParameterInfo& ParameterInfo, FLinearColor& OutValue) const
{
	FMaterialParameterMetadata Result;
	if (GetParameterDefaultValue(EMaterialParameterType::Vector, ParameterInfo, Result))
	{
		OutValue = Result.Value.AsLinearColor();
		return true;
	}
	return false;
}

bool UMaterialInterface::GetDoubleVectorParameterDefaultValue(const FHashedMaterialParameterInfo& ParameterInfo, FVector4& OutValue) const
{
	FMaterialParameterMetadata Result;
	if (GetParameterDefaultValue(EMaterialParameterType::DoubleVector, ParameterInfo, Result))
	{
		OutValue = Result.Value.AsVector4d();
		return true;
	}
	return false;
}

bool UMaterialInterface::GetTextureParameterDefaultValue(const FHashedMaterialParameterInfo& ParameterInfo, class UTexture*& OutValue) const
{
	FMaterialParameterMetadata Result;
	if (GetParameterDefaultValue(EMaterialParameterType::Texture, ParameterInfo, Result))
	{
		OutValue = Result.Value.Texture;
		return true;
	}
	return false;
}

#if WITH_EDITOR
bool UMaterialInterface::GetStaticSwitchParameterDefaultValue(const FHashedMaterialParameterInfo& ParameterInfo, bool& OutValue, FGuid& OutExpressionGuid) const
{
	FMaterialParameterMetadata Result;
	if (GetParameterDefaultValue(EMaterialParameterType::StaticSwitch, ParameterInfo, Result))
	{
		OutExpressionGuid = Result.ExpressionGuid;
		OutValue = Result.Value.AsStaticSwitch();
		return true;
	}
	return false;
}

bool UMaterialInterface::GetStaticComponentMaskParameterDefaultValue(const FHashedMaterialParameterInfo& ParameterInfo, bool& OutR, bool& OutG, bool& OutB, bool& OutA, FGuid& OutExpressionGuid) const
{
	FMaterialParameterMetadata Result;
	if (GetParameterDefaultValue(EMaterialParameterType::StaticComponentMask, ParameterInfo, Result))
	{
		OutExpressionGuid = Result.ExpressionGuid;
		OutR = Result.Value.Bool[0];
		OutG = Result.Value.Bool[1];
		OutB = Result.Value.Bool[2];
		OutA = Result.Value.Bool[3];
		return true;
	}
	return false;
}

#endif // WITH_EDITOR

void UMaterialInterface::GetAllParametersOfType(EMaterialParameterType Type, TMap<FMaterialParameterInfo, FMaterialParameterMetadata>& OutParameters) const
{
	OutParameters.Reset();
	// The non-virtual call returns this object's own data, so this object is its owner. UMaterialInstance, whose
	// GetCachedExpressionData can return a parent's data, overrides this function.
	UMaterialInterface::GetCachedExpressionData().GetAllParametersOfType(Type, OutParameters, *this);
}

void UMaterialInterface::GetAllParameterInfoOfType(EMaterialParameterType Type, TArray<FMaterialParameterInfo>& OutParameterInfo, TArray<FGuid>& OutParameterIds) const
{
	OutParameterInfo.Reset();
	OutParameterIds.Reset();
	GetCachedExpressionData().GetAllParameterInfoOfType(Type, OutParameterInfo, OutParameterIds);
}

void UMaterialInterface::GetAllScalarParameterInfo(TArray<FMaterialParameterInfo>& OutParameterInfo, TArray<FGuid>& OutParameterIds) const
{
	GetAllParameterInfoOfType(EMaterialParameterType::Scalar, OutParameterInfo, OutParameterIds);
}

void UMaterialInterface::GetAllVectorParameterInfo(TArray<FMaterialParameterInfo>& OutParameterInfo, TArray<FGuid>& OutParameterIds) const
{
	GetAllParameterInfoOfType(EMaterialParameterType::Vector, OutParameterInfo, OutParameterIds);
}

void UMaterialInterface::GetAllDoubleVectorParameterInfo(TArray<FMaterialParameterInfo>& OutParameterInfo, TArray<FGuid>& OutParameterIds) const
{
	GetAllParameterInfoOfType(EMaterialParameterType::DoubleVector, OutParameterInfo, OutParameterIds);
}

void UMaterialInterface::GetAllTextureParameterInfo(TArray<FMaterialParameterInfo>& OutParameterInfo, TArray<FGuid>& OutParameterIds) const
{
	GetAllParameterInfoOfType(EMaterialParameterType::Texture, OutParameterInfo, OutParameterIds);
}

void UMaterialInterface::GetAllTextureCollectionParameterInfo(TArray<FMaterialParameterInfo>& OutParameterInfo, TArray<FGuid>& OutParameterIds) const
{
	GetAllParameterInfoOfType(EMaterialParameterType::TextureCollection, OutParameterInfo, OutParameterIds);
}

void UMaterialInterface::GetAllParameterCollectionParameterInfo(TArray<FMaterialParameterInfo>& OutParameterInfo, TArray<FGuid>& OutParameterIds) const
{
	GetAllParameterInfoOfType(EMaterialParameterType::ParameterCollection, OutParameterInfo, OutParameterIds);
}

void UMaterialInterface::GetAllRuntimeVirtualTextureParameterInfo(TArray<FMaterialParameterInfo>& OutParameterInfo, TArray<FGuid>& OutParameterIds) const
{
	GetAllParameterInfoOfType(EMaterialParameterType::RuntimeVirtualTexture, OutParameterInfo, OutParameterIds);
}

void UMaterialInterface::GetAllSparseVolumeTextureParameterInfo(TArray<FMaterialParameterInfo>& OutParameterInfo, TArray<FGuid>& OutParameterIds) const
{
	GetAllParameterInfoOfType(EMaterialParameterType::SparseVolumeTexture, OutParameterInfo, OutParameterIds);
}

void UMaterialInterface::GetAllMaterialCacheFieldParameterInfo(TArray<FMaterialParameterInfo>& OutParameterInfo, TArray<FGuid>& OutParameterIds) const
{
	GetAllParameterInfoOfType(EMaterialParameterType::MaterialCacheField, OutParameterInfo, OutParameterIds);
}

void UMaterialInterface::GetAllToonProfileParameterInfo(TArray<FMaterialParameterInfo>& OutParameterInfo, TArray<FGuid>& OutParameterIds) const
{
	GetAllParameterInfoOfType(EMaterialParameterType::ToonProfile, OutParameterInfo, OutParameterIds);
}

void UMaterialInterface::GetAllFontParameterInfo(TArray<FMaterialParameterInfo>& OutParameterInfo, TArray<FGuid>& OutParameterIds) const
{
	GetAllParameterInfoOfType(EMaterialParameterType::Font, OutParameterInfo, OutParameterIds);
}

#if WITH_EDITORONLY_DATA
void UMaterialInterface::GetAllStaticSwitchParameterInfo(TArray<FMaterialParameterInfo>&OutParameterInfo, TArray<FGuid>&OutParameterIds) const
{
	GetAllParameterInfoOfType(EMaterialParameterType::StaticSwitch, OutParameterInfo, OutParameterIds);
}

void UMaterialInterface::GetAllStaticComponentMaskParameterInfo(TArray<FMaterialParameterInfo>&OutParameterInfo, TArray<FGuid>&OutParameterIds) const
{
	GetAllParameterInfoOfType(EMaterialParameterType::StaticComponentMask, OutParameterInfo, OutParameterIds);
}
#endif // WITH_EDITOR

bool UMaterialInterface::GetRefractionSettings(float& OutBiasValue) const
{
	return false;
}

bool UMaterialInterface::GetUserSceneTextureOverride(FName& InOutName) const
{
	return false;
}

FName UMaterialInterface::GetUserSceneTextureOutput(const UMaterial* Base) const
{
	FName Result = NAME_None;

	// Replacing tonemapper can't override output.
	if (Base->BlendableLocation != BL_ReplacingTonemapper)
	{
		// UserSceneTexture output overrides are stored under key "NAME_None".  We store them in the override lookup to save space
		// in the base structure, by avoiding a separate field just for the output override.
		if (!GetUserSceneTextureOverride(Result) && Base)
		{
			// If no override was found, get the result from the base material
			Result = FName(Base->UserSceneTexture);
		}
	}
	return Result;

}

// Certain implementations support overrides to the base material setting, default behavior is to just return the value from the base material
EBlendableLocation UMaterialInterface::GetBlendableLocation(const UMaterial* Base) const
{
	check(Base);
	return Base->BlendableLocation;
}
int32 UMaterialInterface::GetBlendablePriority(const UMaterial* Base) const
{
	check(Base);
	return Base->BlendablePriority;
}


#if WITH_EDITOR
bool UMaterialInterface::GetParameterDesc(const FHashedMaterialParameterInfo& ParameterInfo, FString& OutDesc) const
{
	for (int32 TypeIndex = 0; TypeIndex < NumMaterialParameterTypes; ++TypeIndex)
	{
		FMaterialParameterMetadata Meta;
		if (GetParameterValue((EMaterialParameterType)TypeIndex, ParameterInfo, Meta, EMaterialGetParameterValueFlags::CheckNonOverrides))
		{
			OutDesc = Meta.Description;
			return true;
		}
	}
	return false;
}

bool UMaterialInterface::GetGroupName(const FHashedMaterialParameterInfo& ParameterInfo, FName& OutDesc) const
{
	for (int32 TypeIndex = 0; TypeIndex < NumMaterialParameterTypes; ++TypeIndex)
	{
		FMaterialParameterMetadata Meta;
		if (GetParameterValue((EMaterialParameterType)TypeIndex, ParameterInfo, Meta, EMaterialGetParameterValueFlags::CheckNonOverrides))
		{
			OutDesc = Meta.Group;
			return true;
		}
	}
	return false;
}

bool UMaterialInterface::GetParameterSortPriority(const FHashedMaterialParameterInfo& ParameterInfo, int32& OutSortPriority) const
{
	for (int32 TypeIndex = 0; TypeIndex < NumMaterialParameterTypes; ++TypeIndex)
	{
		FMaterialParameterMetadata Meta;
		if (GetParameterValue((EMaterialParameterType)TypeIndex, ParameterInfo, Meta, EMaterialGetParameterValueFlags::CheckNonOverrides))
		{
			OutSortPriority = Meta.SortPriority;
			return true;
		}
	}
	return false;
}
#endif // WITH_EDITOR

UMaterial* UMaterialInterface::GetBaseMaterial()
{
	return GetMaterial();
}

void UMaterialInterface::OnAssignedAsOverride(const UObject* Owner)
{

}

void UMaterialInterface::OnRemovedAsOverride(const UObject* Owner)
{

}

bool DoesMaterialUseTexture(const UMaterialInterface* Material,const UTexture* CheckTexture)
{
	//Do not care if we're running dedicated server
	if (FPlatformProperties::IsServerOnly())
	{
		return false;
	}

	TArray<UTexture*> Textures;
	Material->GetUsedTextures(Textures);
	for (int32 i = 0; i < Textures.Num(); i++)
	{
		if (Textures[i] == CheckTexture)
		{
			return true;
		}
	}
	return false;
}

float UMaterialInterface::GetOpacityMaskClipValue() const
{
	return 0.0f;
}

EBlendMode UMaterialInterface::GetBlendMode() const
{
	return BLEND_Opaque;
}

bool UMaterialInterface::IsTwoSided() const
{
	return false;
}

bool UMaterialInterface::IsThinSurface() const
{
	return false;
}

bool UMaterialInterface::IsDitheredLODTransition() const
{
	return false;
}

bool UMaterialInterface::IsTranslucencyWritingCustomDepth() const
{
	return false;
}

bool UMaterialInterface::IsTranslucencyWritingVelocity() const
{
	return false;
}

bool UMaterialInterface::IsTranslucencyVelocityFromDepth() const
{
	return false;
}

bool UMaterialInterface::IsTranslucencyWritingFrontLayerTransparency() const
{
	return false;
}

bool UMaterialInterface::IsMasked() const
{
	return false;
}

FDisplacementScaling UMaterialInterface::GetDisplacementScaling() const
{
	return FDisplacementScaling();
}

bool UMaterialInterface::IsDisplacementFadeEnabled() const
{
	return false;
}

FDisplacementFadeRange UMaterialInterface::GetDisplacementFadeRange() const
{
	return FDisplacementFadeRange();
}

float UMaterialInterface::GetMaxWorldPositionOffsetDisplacement() const
{
	return 0.0f;
}

bool UMaterialInterface::ShouldAlwaysEvaluateWorldPositionOffset() const
{
	return false;
}

bool UMaterialInterface::HasPixelAnimation() const
{
	return false;
}

bool UMaterialInterface::IsDeferredDecal() const
{
	return false;
}

bool UMaterialInterface::IsUIMaterial() const
{
	return false;
}

bool UMaterialInterface::IsPostProcessMaterial() const
{
	return false;
}

bool UMaterialInterface::IsLightFunctionMaterial() const
{
	return false;
}

bool UMaterialInterface::GetCastDynamicShadowAsMasked() const
{
	return false;
}

bool UMaterialInterface::HasVertexInterpolator() const
{
	return false;
}

bool UMaterialInterface::HasCustomizedUVs() const
{
	return false;
}

bool UMaterialInterface::WritesToRuntimeVirtualTexture() const
{
	return false;
}

bool UMaterialInterface::HasMeshPaintTexture() const
{
	return false;
}

bool UMaterialInterface::HasCustomPrimitiveData() const
{
	return false;
}

FMaterialShadingModelField UMaterialInterface::GetShadingModels() const
{
	return MSM_DefaultLit;
}

ETranslucencyLightingMode UMaterialInterface::GetTranslucencyLightingMode() const
{
	return TLM_VolumetricNonDirectional;
}

bool UMaterialInterface::IsShadingModelFromMaterialExpression() const
{
	return false;
}

bool UMaterialInterface::CastsRayTracedShadows() const
{
	return true;
}

bool UMaterialInterface::IsTessellationEnabled() const
{
	return false;
}

bool UMaterialInterface::HasSubstrateRoughnessTracking() const
{
	return true;
}

bool UMaterialInterface::IsCompatibleWithLumenCardSharing() const
{
	return false;
}

void UMaterialInterface::SetFeatureLevelToCompile(ERHIFeatureLevel::Type FeatureLevel, bool bShouldCompile)
{
	uint32 FeatureLevelBit = (1 << FeatureLevel);
	if (bShouldCompile)
	{
		FeatureLevelsToForceCompile |= FeatureLevelBit;
	}
	else
	{
		FeatureLevelsToForceCompile &= (~FeatureLevelBit);
	}
}

uint32 UMaterialInterface::FeatureLevelsForAllMaterials = 0;

void UMaterialInterface::SetGlobalRequiredFeatureLevel(ERHIFeatureLevel::Type FeatureLevel, bool bShouldCompile)
{
	uint32 FeatureLevelBit = (1 << FeatureLevel);
	if (bShouldCompile)
	{
		FeatureLevelsForAllMaterials |= FeatureLevelBit;
	}
	else
	{
		FeatureLevelsForAllMaterials &= (~FeatureLevelBit);
	}
}


uint32 UMaterialInterface::GetFeatureLevelsToCompileForRendering() const
{
	return FeatureLevelsToForceCompile | GetFeatureLevelsToCompileForAllMaterials();
}

void UMaterialInterface::UpdateMaterialRenderProxy(FMaterialRenderProxy& Proxy)
{
	// no 0 pointer
	check(&Proxy);

	// The render commands get copies of the profile settings, because the profiles can change on the game thread while the commands run.
	FMaterialRenderProxy* InProxy = &Proxy;

	// For better performance we only update SubsurfaceProfileRT if the feature is used and substrate is not enabled
	// When Substrate is enabled, this is ONLY used as an override for Subsurface Profile on material instance (override all Subsurface Profiles at once for now)
	if (UseSubsurfaceProfile(GetShadingModels()) && !Substrate::IsSubstrateEnabled())
	{
		USubsurfaceProfile* LocalSubsurfaceProfile = GetSubsurfaceProfile_Internal();

		FSubsurfaceProfileStruct Settings;
		if (LocalSubsurfaceProfile)
		{
			Settings = LocalSubsurfaceProfile->Settings;
		}

		const UE::Materials::FMaterialProfileType* SubsurfaceType = SubsurfaceProfile::GetMaterialProfileType();
		ENQUEUE_RENDER_COMMAND(UpdateMaterialRenderProxySubsurface)(
		[Settings, LocalSubsurfaceProfile, SubsurfaceType, InProxy](FRHICommandListImmediate& RHICmdList)
		{
			if (LocalSubsurfaceProfile)
			{
				const uint32 AllocationId = GSubsurfaceProfileTextureObject.AddOrUpdateProfile(Settings, LocalSubsurfaceProfile);
				check(AllocationId >= 0 && AllocationId < MAX_SUBSURFACE_PROFILE_COUNT);
			}
			InProxy->SetSubsurfaceProfileRT({ SubsurfaceType, LocalSubsurfaceProfile });
		});
	}

	if (Substrate::IsSubstrateEnabled())
	{
		// Specular profiles
		{
			struct FEntry
			{
				USpecularProfile* Profile = nullptr;
				FSpecularProfileStruct Settings;
				const FTextureReference* Texture = nullptr;
				FGuid Guid;

				explicit FEntry(USpecularProfile* InProfile)
					: Profile(InProfile)
				{
					if (Profile)
					{
						Settings = Profile->Settings;
						Guid = Profile->Guid;
						if (!Settings.IsProcedural())
						{
							Texture = &Settings.Texture->TextureReference;
						}
					}
				}
			};
			TArray<FEntry> Entries;
			for (int32 It = 0, Count = NumSpecularProfile_Internal(); It < Count; ++It)
			{
				Entries.Emplace(GetSpecularProfile_Internal(It));
			}

			USpecularProfile* OverrideProfile = GetSpecularProfileOverride_Internal();
			if (Entries.Num() > 0 || OverrideProfile)
			{
				const FEntry Override(OverrideProfile);
				const UE::Materials::FMaterialProfileType* SpecularType = SpecularProfile::GetMaterialProfileType();
				ENQUEUE_RENDER_COMMAND(UpdateMaterialRenderProxySpecular)(
				[InProxy, Entries, Override, SpecularType](FRHICommandListImmediate& RHICmdList)
				{
					InProxy->ClearSpecularProfileRT();
					for (const FEntry& Entry : Entries)
					{
						// The parameter name exists only once the profile is registered, so resolve it here on the render thread.
						FName ParameterName;
						if (Entry.Profile)
						{
							const uint32 AllocationId = SpecularProfile::AddOrUpdateProfile(Entry.Profile, Entry.Guid, Entry.Settings, Entry.Texture);
							check(AllocationId >= 0 && AllocationId < MAX_SPECULAR_PROFILE_COUNT);
							ParameterName = SpecularProfile::GetSpecularProfileParameterName(Entry.Profile);
						}
						InProxy->AddSpecularProfileRT({ SpecularType, Entry.Profile }, ParameterName);
					}

					if (Override.Profile)
					{
						SpecularProfile::AddOrUpdateProfile(Override.Profile, Override.Guid, Override.Settings, Override.Texture);
					}

					InProxy->SetSpecularProfileOverrideRT({ SpecularType, Override.Profile });
				});
			}
		}

		// Subsurface profiles
		{
			struct FEntry
			{
				USubsurfaceProfile* Profile = nullptr;
				FSubsurfaceProfileStruct Settings;
				FName ParameterName;
			};
			TArray<FEntry> Entries;
			for (int32 It = 0, Count = NumSubsurfaceProfileRoot_Internal(); It < Count; ++It)
			{
				FEntry& Entry = Entries.AddDefaulted_GetRef();
				Entry.Profile = GetSubsurfaceProfileRoot_Internal(It);
				if (Entry.Profile)
				{
					Entry.Settings = Entry.Profile->Settings;
					Entry.ParameterName = SubsurfaceProfile::CreateSubsurfaceProfileParameterName(Entry.Profile);
				}
			}
			// The shader's parameter is named after the root material's profile, so an instance's own profile is only sent as the override below.
			const UMaterial* RootMaterial = Entries.IsEmpty() ? GetMaterial_Concurrent() : nullptr;
			if (RootMaterial && RootMaterial->SubsurfaceProfile)
			{
				FEntry& Entry = Entries.AddDefaulted_GetRef();
				Entry.Profile = RootMaterial->SubsurfaceProfile;
				Entry.Settings = Entry.Profile->Settings;
				Entry.ParameterName = SubsurfaceProfile::CreateSubsurfaceProfileParameterName(Entry.Profile);
			}

			USubsurfaceProfile* SubsurfaceProfileOverride = GetSubsurfaceProfileOverride_Internal();
			FSubsurfaceProfileStruct SubsurfaceProfileOverrideSettings;
			if (SubsurfaceProfileOverride)
			{
				SubsurfaceProfileOverrideSettings = SubsurfaceProfileOverride->Settings;
			}

			const UE::Materials::FMaterialProfileType* SubsurfaceType = SubsurfaceProfile::GetMaterialProfileType();
			ENQUEUE_RENDER_COMMAND(UpdateMaterialRenderProxySubsurfaceProfiles)(
			[InProxy, Entries, SubsurfaceProfileOverride, SubsurfaceProfileOverrideSettings, SubsurfaceType](FRHICommandListImmediate& RHICmdList)
			{
				InProxy->ClearSubsurfaceProfileRT();
				for (const FEntry& Entry : Entries)
				{
					if (Entry.Profile)
					{
						const uint32 AllocationId = GSubsurfaceProfileTextureObject.AddOrUpdateProfile(Entry.Settings, Entry.Profile);
						check(AllocationId >= 0 && AllocationId < MAX_SUBSURFACE_PROFILE_COUNT);
					}
					InProxy->AddSubsurfaceProfileRT({ SubsurfaceType, Entry.Profile }, Entry.ParameterName);
				}

				if (SubsurfaceProfileOverride)
				{
					GSubsurfaceProfileTextureObject.AddOrUpdateProfile(SubsurfaceProfileOverrideSettings, SubsurfaceProfileOverride);
				}

				InProxy->SetSubsurfaceProfileRT({ SubsurfaceType, SubsurfaceProfileOverride });
			});
		}
	}

	GetPartial<FMaterialInterfaceExtension>().SyncRenderProxyProfiles(Proxy);
}

#if WITH_EDITOR
bool UMaterialInterface::ShouldStripUnusedDefaultTextures()
{
	return GShouldStripUnusedDefaultTextures;
}

TArray<const FMaterialResource*, TInlineAllocator<4>> UMaterialInterface::GetCookedCacheMaterialResources() const
{
	TArray<const FMaterialResource*, TInlineAllocator<4>> CookedResources;
	UE::Materials::GetMaterialCookHost().GetCookedCacheMaterialResources(*this, CookedResources);
	return CookedResources;
}

void UMaterialInterface::StripUnusedDefaultTextures(const bool bInKeepProjectPrivateTextures)
{
	SCOPE_CYCLE_COUNTER(STAT_MaterialInterface_StripUnusedDefaultTextures);

	if (!ShouldStripUnusedDefaultTextures())
	{
		static bool bWarnedOnce = false;
		if (!bWarnedOnce)
		{
			UE_LOGF(LogMaterial, Warning, "Calling StripUnusedDefaultTextures even though ShouldStripUnusedDefaultTextures returns false.");
			bWarnedOnce = true;
		}

		return;
	}

	TArray<TObjectPtr<UObject>> UsedTextures;
	const bool bValidUsedTextures = TryGetUsedTexturesInCookCache(UsedTextures);

	if (!bValidUsedTextures)
	{
		if (!bInKeepProjectPrivateTextures)
		{
			// Textures will be kept in Parent material
			ReferencedDefaultTextures.Empty();
		}

		return;
	}

	for (int32 Idx = 0; Idx < ReferencedDefaultTextures.Num(); ++Idx)
	{
		const TObjectPtr<UObject> CurrentTexture = ReferencedDefaultTextures[Idx];

		if (!CurrentTexture)
		{
			continue;
		}

		// Check for project private textures (PKC_NotExternallyReferenceable)
		const UPackage* TexturePackage = CurrentTexture->GetPackage();
		const UPackage* OwnPackage = GetPackage();

		if (!TexturePackage || !OwnPackage)
		{
			continue;
		}

		const bool bUsedTexture = UsedTextures.Contains(CurrentTexture);
		bool bRemoveTexture = !bUsedTexture;
		const bool bIsPackagePrivate = TexturePackage->GetAssetAccessSpecifier() == EAssetAccessSpecifier::Private;

		if (!bInKeepProjectPrivateTextures)
		{
			// We are in a Material Instance, check for private package and mount points
			if (bIsPackagePrivate)
			{
				const FName OwnMountPointName = FPackageName::GetPackageMountPoint(FNameBuilder(OwnPackage->GetFName()).ToView());
				const FName TextureMountPointName = FPackageName::GetPackageMountPoint(FNameBuilder(TexturePackage->GetFName()).ToView());

				if (!OwnMountPointName.IsNone() && !TextureMountPointName.IsNone())
				{
					if (!UE::AssetAccessRestrictions::IsMountPointAllowedToReferencePrivateAssetsFrom(OwnMountPointName, TextureMountPointName))
					{
						// Private package that this mount point may not reference -> remove texture
						bRemoveTexture = true;
					}
				}
				else
				{
					// Private package and None mount points -> remove texture
					bRemoveTexture = true;
				}
			}
		}
		else
		{
			// We are in a Material, we only remove if the package is not private
			bRemoveTexture &= !bIsPackagePrivate;
		}

		if (bRemoveTexture)
		{
			ReferencedDefaultTextures[Idx] = nullptr;
		}
	}
}
#endif // WITH_EDITOR

bool FMaterialTextureInfo::IsValid(bool bCheckTextureIndex) const
{ 
#if WITH_EDITORONLY_DATA
	if (bCheckTextureIndex && (TextureIndex < 0 || TextureIndex >= TEXSTREAM_MAX_NUM_TEXTURES_PER_MATERIAL))
	{
		return false;
	}
#endif
	return TextureName != NAME_None && SamplingScale > UE_SMALL_NUMBER && UVChannelIndex >= 0 && UVChannelIndex < TEXSTREAM_MAX_NUM_UVCHANNELS;
}

void UMaterialInterface::SortTextureStreamingData(bool bForceSort, bool bFinalSort)
{
#if WITH_EDITOR
	UE::TUniqueLock Lock(TextureStreamingDataMutex);

	FMaterialInterfaceExtension& Extension = GetPartial<FMaterialInterfaceExtension>();
	// In cook that was already done in the save.
	if (!Extension.IsTextureStreamingDataSorted() || bForceSort)
	{
		TSet<const UTexture*> UsedTextures;
		if (bFinalSort)
		{
			TSet<const UTexture*> UnfilteredUsedTextures;
			GetReferencedTexturesAndOverrides(UnfilteredUsedTextures);

			// Sort some of the conditions that could make the texture unstreamable, to make the data leaner.
			// Note that because we are cooking, UStreamableRenderAsset::bIsStreamable is not reliable here.
			for (const UTexture* UnfilteredTexture : UnfilteredUsedTextures)
			{
				if (UnfilteredTexture && UnfilteredTexture->IsPossibleToStreamWhileSaving(GetPackage()))
				{
					UsedTextures.Add(UnfilteredTexture);
				}
			}
		}

		for (int32 Index = 0; Index < TextureStreamingData.Num(); ++Index)
		{
			FMaterialTextureInfo& TextureData = TextureStreamingData[Index];
			UTexture* Texture = Cast<UTexture>(TextureData.TextureReference.ResolveObject());

			// Also, when cooking, only keep textures that are directly referenced by this material to prevent non-deterministic cooking.
			// This would happen if a texture reference resolves to a texture not used anymore by this material. The resolved object could then be valid or not.
			if (Texture && (!bFinalSort || UsedTextures.Contains(Texture)))
			{
				TextureData.TextureName = Texture->GetFName();
			}
			else if (bFinalSort) // In the final sort we remove null names as they will never match.
			{
				TextureStreamingData.RemoveAtSwap(Index);
				--Index;
			}
			else
			{
				TextureData.TextureName = NAME_None;
			}
		}

		// Sort by name to be compatible with FindTextureStreamingDataIndexRange
		// Use stable sort to preserve order and avoid non-determinism from multi-platform cooks.
		TextureStreamingData.StableSort([](const FMaterialTextureInfo& Lhs, const FMaterialTextureInfo& Rhs) 
		{ 
			// Sort by register indices when the name are the same, as when initially added in the streaming data.
			if (Lhs.TextureName == Rhs.TextureName)
			{
				return Lhs.TextureIndex < Rhs.TextureIndex;

			}
			return Lhs.TextureName.LexicalLess(Rhs.TextureName); 
		});
		Extension.SetTextureStreamingDataSorted(true);
	}
#endif // WITH_EDITOR
}

bool UMaterialInterface::FindTextureStreamingDataIndexRange(FName TextureName, int32& LowerIndex, int32& HigherIndex) const
{
#if WITH_EDITOR
	UE::TUniqueLock Lock(TextureStreamingDataMutex);
#endif

#if WITH_EDITORONLY_DATA
	// Because of redirectors (when textures are renammed), the texture names might be invalid and we need to udpate the data at every load.
	// Normally we would do that in the post load, but since the process needs to resolve the SoftObjectPaths, this is forbidden at that place.
	// As a workaround, we do it on demand. Note that this is not required in cooked build as it is done in the presave.
	const_cast<UMaterialInterface*>(this)->SortTextureStreamingData(false, false);
#endif

	if (CVarStreamingUseMaterialData.GetValueOnGameThread() == 0 || CVarStreamingUseNewMetrics.GetValueOnGameThread() == 0)
	{
		return false;
	}

	const int32 NumTextureSteamingData = TextureStreamingData.Num();
	for (int32 Index = 0; Index < NumTextureSteamingData; ++Index)
	{
		if (TextureStreamingData[Index].TextureName == TextureName)
		{
			// Find the range of entries for this texture. 
			// This is possible because the same texture could be bound to several register and also be used with different sampling UV.
			LowerIndex = Index;
			while (Index + 1 < NumTextureSteamingData && TextureStreamingData[Index + 1].TextureName == TextureName)
			{
				++Index;
			}
			HigherIndex = Index;
			return true;
		}
	}
	return false;
}

void UMaterialInterface::SetTextureStreamingData(const TArray<FMaterialTextureInfo>& InTextureStreamingData)
{
	{
#if WITH_EDITOR
		UE::TUniqueLock Lock(TextureStreamingDataMutex);
#endif

		TextureStreamingData = InTextureStreamingData;
#if WITH_EDITORONLY_DATA
		GetPartial<FMaterialInterfaceExtension>().ResetTextureStreamingDataBuildState(InTextureStreamingData.Num() ? MATERIAL_TEXTURE_STREAMING_DATA_VERSION : 0);
#endif
		SortTextureStreamingData(true, false);
	}

	// The texture sampling cache was built from the previous TextureStreamingData (sampling scales per texture).
	// Rebuild it outside the TextureStreamingData lock, CalculateTexturesSamplingInfo reads that data.
	if (UE::MaterialInterface::Private::IsTexturesSamplingCacheRefreshEnabled())
	{
		CacheTexturesSamplingInfo();
	}
}

float FTextureSamplingInfo::GetTextureDensity(const FMeshUVChannelInfo& UVChannelData) const
{
	float TextureDensity = 0.0f;
	for (int32 Index = 0; Index < MAX_TEXCOORDS; ++Index)
	{
		const float SamplingScale = ChannelMinSamplingScale[Index];
		TextureDensity = FMath::Max<float>(UVChannelData.LocalUVDensities[Index] / SamplingScale, TextureDensity);
	}
	return FMath::IsNearlyZero(TextureDensity) ? 0.0f : TextureDensity;
}

float UMaterialInterface::GetTextureDensity(FName TextureName, const FMeshUVChannelInfo& UVChannelData) const
{
#if WITH_EDITOR
	UE::TUniqueLock Lock(TextureStreamingDataMutex);
#endif

	ensure(UVChannelData.bInitialized);

	int32 LowerIndex = INDEX_NONE;
	int32 HigherIndex = INDEX_NONE;
	if (FindTextureStreamingDataIndexRange(TextureName, LowerIndex, HigherIndex))
	{
		// Compute the max, at least one entry will be valid. 
		float MaxDensity = 0;
		for (int32 Index = LowerIndex; Index <= HigherIndex; ++Index)
		{
			const FMaterialTextureInfo& MatchingData = TextureStreamingData[Index];
			ensure(MatchingData.IsValid() && MatchingData.TextureName == TextureName);
			MaxDensity = FMath::Max<float>(UVChannelData.LocalUVDensities[MatchingData.UVChannelIndex] / MatchingData.SamplingScale, MaxDensity);
		}
		return MaxDensity;
	}

	// Otherwise return 0 to indicate the data is not found.
	return 0;
}

uint32 UMaterialInterface::GetFeatureLevelsToCompileForAllMaterials()
{
	return FeatureLevelsForAllMaterials | (1 << GMaxRHIFeatureLevel);
}

bool UMaterialInterface::UseAnyStreamingTexture() const
{
	TArray<UTexture*> Textures;
	GetUsedTextures(Textures);

	for (UTexture* Texture : Textures)
	{
		if (Texture && Texture->IsStreamable())
		{
			return true;
		}
	}
	return false;
}

void UMaterialInterface::PreSave(FObjectPreSaveContext ObjectSaveContext)
{
	Super::PreSave(ObjectSaveContext);
	const ITargetPlatform* TargetPlatform = ObjectSaveContext.GetTargetPlatform();
	if (TargetPlatform && TargetPlatform->RequiresCookedData())
	{
		SortTextureStreamingData(true, true);
	}

#if WITH_EDITORONLY_DATA
	// Make sure the EditorOnlyData is named correctly. Some MI assets have a differently named editor only data that can cause problems in the editor running on cooked data.
	FString EditorOnlyDataName = UE::Materials::GetEditorOnlyDataName(*GetName());
	if (!ObjectSaveContext.IsProceduralSave())
	{
		SafeRenameEditorOnlyData(this, EditorOnlyDataName, true);
	}
#endif // WITH_EDITORONLY_DATA

#if WITH_EDITOR
	if (ObjectSaveContext.IsCooking())
	{
		UE::Materials::GetMaterialCookHost().IncrementMaterialCookStat();
	}
#endif // WITH_EDITOR
}

void UMaterialInterface::CollectSaveOverrides(FObjectCollectSaveOverridesContext SaveContext)
{
	Super::CollectSaveOverrides(SaveContext);

#if WITH_EDITOR
	// ReferencedDefaultTextures and the cached expression data's FunctionInfos inline every default texture / material function reachable.
	// Both are rebuilt by UpdateCachedExpressionData on every editor load and only consumed from disk by cooked packages.
	// So mark them transient for non-cook saves. This keeps the inlined assets out of the uncooked package's direct imports, 
	// which would otherwise fail the PKG_NotExternallyReferenceable save validation.
	if (!SaveContext.IsCooking() && GSkipSavingInlinedReferencesInEditor && !HasAnyFlags(RF_ClassDefaultObject))
	{
		FObjectSaveOverride ObjSaveOverride;

		auto AddTransientPropertyOverride = [&ObjSaveOverride](const UStruct* InOwner, FName InPropertyName)
		{
			if (FProperty* Property = FindFProperty<FProperty>(InOwner, InPropertyName))
			{
				FPropertySaveOverride PropOverride;
				PropOverride.PropertyPath = FFieldPath(Property);
				PropOverride.bMarkTransient = true;
				ObjSaveOverride.PropOverrides.Add(MoveTemp(PropOverride));
			}
		};

		AddTransientPropertyOverride(UMaterialInterface::StaticClass(), GET_MEMBER_NAME_CHECKED(UMaterialInterface, ReferencedDefaultTextures));
		// The cached expression data properties below are not written into uncooked packages, but the reference collector
		// pass UMaterialInterface::Serialize exposes all assets inside the CachedExpressionData as direct imports.
		AddTransientPropertyOverride(FMaterialCachedExpressionData::StaticStruct(), GET_MEMBER_NAME_CHECKED(FMaterialCachedExpressionData, FunctionInfos));
		AddTransientPropertyOverride(FMaterialCachedExpressionData::StaticStruct(), GET_MEMBER_NAME_CHECKED(FMaterialCachedExpressionData, ParameterCollectionInfos));
		AddTransientPropertyOverride(FMaterialCachedExpressionData::StaticStruct(), GET_MEMBER_NAME_CHECKED(FMaterialCachedExpressionData, ReferencedTextureCollections));
		AddTransientPropertyOverride(FMaterialCachedExpressionData::StaticStruct(), GET_MEMBER_NAME_CHECKED(FMaterialCachedExpressionData, NamedGrassTypes));
		AddTransientPropertyOverride(FMaterialCachedExpressionData::StaticStruct(), GET_MEMBER_NAME_CHECKED(FMaterialCachedExpressionData, MaterialCacheTags));
		AddTransientPropertyOverride(FMaterialCachedExpressionData::StaticStruct(), GET_MEMBER_NAME_CHECKED(FMaterialCachedExpressionData, MaterialLayers));

		if (!ObjSaveOverride.PropOverrides.IsEmpty())
		{
			SaveContext.AddSaveOverride(this, MoveTemp(ObjSaveOverride));
		}
	}
#endif // WITH_EDITOR
}

void UMaterialInterface::AddAssetUserData(UAssetUserData* InUserData)
{
	if (InUserData != nullptr)
	{
		UAssetUserData* ExistingData = GetAssetUserDataOfClass(InUserData->GetClass());
		if (ExistingData != nullptr)
		{
			AssetUserData.Remove(ExistingData);
		}
		AssetUserData.Add(InUserData);
	}
}

UAssetUserData* UMaterialInterface::GetAssetUserDataOfClass(TSubclassOf<UAssetUserData> InUserDataClass)
{
	for (int32 DataIdx = 0; DataIdx < AssetUserData.Num(); DataIdx++)
	{
		UAssetUserData* Datum = AssetUserData[DataIdx];
		if (Datum != nullptr && Datum->IsA(InUserDataClass))
		{
			return Datum;
		}
	}
	return nullptr;
}

void UMaterialInterface::RemoveUserDataOfClass(TSubclassOf<UAssetUserData> InUserDataClass)
{
	for (int32 DataIdx = 0; DataIdx < AssetUserData.Num(); DataIdx++)
	{
		UAssetUserData* Datum = AssetUserData[DataIdx];
		if (Datum != nullptr && Datum->IsA(InUserDataClass))
		{
			AssetUserData.RemoveAt(DataIdx);
			return;
		}
	}
}

void UMaterialInterface::EnsureIsComplete()
{
	// TODO:
	// The commented out code is roughly what we want to do to make the shaders ready. However this currently breaks for 
	// material instances, where IsComplete isn't checking for readiness of the parent, and seems to not work even when
	// CacheShaders is called on the parent. For now, to avoid issues with user blueprints failing on their first
	// draw with on demand shader compilation, we do the more direct requests below, which seem to be more reliable.
	
	//if (!IsComplete())
	//{
	//	FScopedSlowTask SlowTask(0.0f, LOCTEXT("CacheShaders", "Caching Shaders..."));
	//	SlowTask.MakeDialog();
	//	CacheShaders(EMaterialShaderPrecompileMode::Synchronous);
	//}

#if WITH_EDITOR
	// Through the tracker rather than only FinishCacheShaders below, so resources whose pending cache an edit cancelled are cached again.
	FinishPendingShaderMaps();

	uint32 FeatureLevelsToCompile = GetFeatureLevelsToCompileForRendering();
	while (FeatureLevelsToCompile != 0)
	{
		const ERHIFeatureLevel::Type FeatureLevel = (ERHIFeatureLevel::Type)FBitSet::GetAndClearNextBit(FeatureLevelsToCompile);
		FMaterialResource* MaterialResource = GetMaterialResource(GetFeatureLevelShaderPlatform_Checked(FeatureLevel));
		if (!MaterialResource)
		{
			continue;
		}

		// A pending cache has no compiling shader map yet, so submitting below would do nothing. Finish it first.
		MaterialResource->FinishCacheShaders();

		if (!MaterialResource->IsGameThreadShaderMapComplete())
		{
			MaterialResource->SubmitCompileJobs_GameThread(EShaderCompileJobPriority::ForceLocal);
			MaterialResource->FinishCompilation(); // this is WITH_EDITOR only
		}
	}
#endif
}

#if WITH_EDITOR
void UMaterialInterface::FinishPendingShaderMaps() const
{
	// The tracker is not transactional; getters reach this inside AutoRTFM transactions (Verse setting dynamic instance parameters).
	UE_AUTORTFM_OPEN
	{
		UE::Materials::GetMaterialBuildHost().AsyncCache_FinishPendingFor(*this);
	};
}

bool UMaterialInterface::HasPendingShaderMaps() const
{
	// The tracker is not transactional; dynamic instances are created and edited inside AutoRTFM transactions (Verse).
	bool bPending = false;
	UE_AUTORTFM_OPEN
	{
		bPending = UE::Materials::GetMaterialBuildHost().AsyncCache_HasPendingShaderMaps(*this);
	};
	return bPending;
}
#endif

void UMaterialInterface::FilterOutPlatformShadingModels(const EShaderPlatform InPlatform, FMaterialShadingModelField& ShadingModels)
{
	const FStaticShaderPlatform Platform(InPlatform);
	uint32 ShadingModelsMask = GetPlatformShadingModelsMask(Platform);
	if (ShadingModelsMask != 0xFFFFFFFF)
	{
		ShadingModelsMask |= (1u << MSM_Strata); // Substrate is implicitly enabled
		uint16 FilteredShadingModels = (ShadingModels.GetShadingModelField() & ShadingModelsMask);
		ShadingModels.SetShadingModelField(FilteredShadingModels);
		if (!ShadingModels.IsValid())
		{
			ShadingModels = FMaterialShadingModelField(MSM_DefaultLit);
		}
	}

	if (ShadingModels.CountShadingModels() > 1 && !AllowPerPixelShadingModels(Platform))
	{
		ShadingModels = ShadingModels.GetFirstShadingModel();
	}
}

FInt32Range UMaterialInterface::BuildQualityLevelRange(TOptional<EMaterialQualityLevel::Type>  InQualityLevel)
{
	FInt32Range QualityLevelRange(0, EMaterialQualityLevel::Num - 1);

	if (InQualityLevel.IsSet())
	{
		EMaterialQualityLevel::Type QualityLevel = InQualityLevel.GetValue();
		ensure(QualityLevel != EMaterialQualityLevel::Num);

		if (QualityLevel == EMaterialQualityLevel::Num)
		{
			QualityLevel = GetCurrentMaterialQualityLevelChecked();
		}
		QualityLevelRange = FInt32Range(QualityLevel, QualityLevel);
	}

	return QualityLevelRange;
}

FInt32Range UMaterialInterface::BuildShaderPlatformRange(TOptional<EShaderPlatform> InShaderPlatform)
{
#if WITH_EDITOR
	FInt32Range ShaderPlatformRange(0, EShaderPlatform::SP_NumPlatforms - 1);

	if (InShaderPlatform.IsSet())
	{
		EShaderPlatform ShaderPlatform = InShaderPlatform.GetValue();
		ensure(ShaderPlatform != EShaderPlatform::SP_NumPlatforms);

		if (ShaderPlatform == EShaderPlatform::SP_NumPlatforms)
		{
			ShaderPlatform = GetMaxShaderPlatformChecked();
		}
		ShaderPlatformRange = FInt32Range(ShaderPlatform, ShaderPlatform);
	}
#else
	const EShaderPlatform RuntimeShaderPlatform = GShaderPlatformForFeatureLevel[GetRuntimeSwitchedFeatureLevel()];
	FInt32Range ShaderPlatformRange(RuntimeShaderPlatform, RuntimeShaderPlatform);
#endif

	return ShaderPlatformRange;
}

#if WITH_EDITORONLY_DATA
UMaterialInterfaceEditorOnlyData* UMaterialInterface::GetEditorOnlyData()
{
	return UE::Materials::GetMaterialEditorOnlyDataHost().GetMaterialInterfaceEditorOnlyData(*this);
}

const UMaterialInterfaceEditorOnlyData* UMaterialInterface::GetEditorOnlyData() const
{
	return UE::Materials::GetMaterialEditorOnlyDataHost().GetMaterialInterfaceEditorOnlyData(*this);
}

#endif // WITH_EDITORONLY_DATA

bool UMaterialInterface::Rename(const TCHAR* NewName, UObject* NewOuter, ERenameFlags Flags)
{
	bool bRenamed = Super::Rename(NewName, NewOuter, Flags);
#if WITH_EDITORONLY_DATA
	// if we have EditorOnlyData, also rename it if we are changing the material's name
	if (bRenamed && NewName && UE::Materials::GetMaterialEditorOnlyDataHost().GetEditorOnlyDataObject(*this) != nullptr)
	{
		FString EditorOnlyDataName = UE::Materials::GetEditorOnlyDataName(NewName);
		bRenamed = SafeRenameEditorOnlyData(this, EditorOnlyDataName, false);
	}
#endif
	return bRenamed;
}

namespace UE::Private
{
	bool GEnableTexturesSamplingStreamingCache = false;
	static FAutoConsoleVariableRef CVarEnableTexturesSamplingStreamingCache(
		TEXT("r.Streaming.EnableTexturesSamplingStreamingCache"),
		GEnableTexturesSamplingStreamingCache,
		TEXT("Enables caching of material texture sampling. Used by FSimpleStreamableAssetManager's primary gather path (FStaticMeshSceneProxy / Nanite::FSceneProxy GetStreamableRenderAssetInfo) and by texture streaming in a cooked build. The cache is automatically enabled when FSimpleStreamableAssetManager is enabled.\n")
		TEXT("Read-only - must be set before the first UMaterialInterface is constructed, because the per-material lock guarding the cache is only allocated when this is enabled."),
		ECVF_ReadOnly);
}

namespace UE::MaterialInterface::Private
{
	static int32 GRefreshStaleMaterialSamplingCache = 1;
	static FAutoConsoleVariableRef CVarRefreshStaleMaterialSamplingCache(
		TEXT("s.StreamableAssets.SimpleStreamableAssetManager.RefreshStaleMaterialSamplingCache"),
		GRefreshStaleMaterialSamplingCache,
		TEXT("When enabled, material texture sampling caches (used by FSimpleStreamableAssetManager) that were built while the material shader map or some of its textures were still compiling are tracked as stale and rebuilt once compilation finishes, before the affected primitives are re-registered.\n")
		TEXT("Only active in uncooked runs (editor, PIE, uncooked -game), where shaders and textures compile asynchronously. Cooked builds load complete shader maps and are not affected.\n")
		TEXT("0: off (stock 5.8 behavior). 1: on (default)."),
		ECVF_Default);

	/*
	 * The bookkeeping below (atomics, the stale map and its lock, the per-thread record) is process-wide state that is not
	 * transactional. Material caches can be built and published inside AutoRTFM transactions (Verse creating dynamic
	 * instances or setting their parameters), so every access runs in the open. If a transaction aborts, an entry may refer
	 * to an object that never existed; it is harmless (a stale marker only triggers a rebuild) and is pruned like the entries
	 * of destroyed materials.
	 */

	/** Bumped each time inputs of the caches change (shader maps or textures finished compiling). */
	static std::atomic<uint32> GTexturesSamplingCacheInputsGeneration{1};
	static std::atomic<int32> GNumStaleTexturesSamplingCaches{0};
	static FCriticalSection GStaleTexturesSamplingCachesLock;
	/** Stale material -> inputs generation at the time its cache was built. */
	static TMap<FObjectKey, uint32> GStaleTexturesSamplingCaches;
	/** Incremented on every cache publish, so a reader can tell that a cache and its stale marker were both replaced while it read them. */
	static std::atomic<uint64> GTexturesSamplingCachePublishSequence{0};

	bool IsTexturesSamplingCacheRefreshEnabled()
	{
		return GRefreshStaleMaterialSamplingCache != 0 && !FPlatformProperties::RequiresCookedData();
	}

	/**
	 * Stale caches are tracked in every uncooked run, whatever the cvar says, so a cache built while the refresh was turned
	 * off is still known to be stale when it is turned back on. The cvar only controls the refresh.
	 */
	static bool IsTexturesSamplingCacheStaleTrackingEnabled()
	{
		return !FPlatformProperties::RequiresCookedData();
	}

	static int32 GetNumStaleTexturesSamplingCaches()
	{
		int32 Num = 0;
		UE_AUTORTFM_OPEN
		{
			Num = GNumStaleTexturesSamplingCaches.load(std::memory_order_relaxed);
		};
		return Num;
	}

	bool HasStaleTexturesSamplingCaches()
	{
		return GetNumStaleTexturesSamplingCaches() > 0;
	}

	static uint32 GetTexturesSamplingCacheInputsGeneration()
	{
		uint32 Generation = 0;
		UE_AUTORTFM_OPEN
		{
			Generation = GTexturesSamplingCacheInputsGeneration.load(std::memory_order_relaxed);
		};
		return Generation;
	}

	void BumpTexturesSamplingCacheInputsGeneration()
	{
		// Bumped even while the refresh is disabled, so caches tracked as stale before it was disabled are rebuilt once it
		// is enabled again. A single relaxed increment.
		UE_AUTORTFM_OPEN
		{
			GTexturesSamplingCacheInputsGeneration.fetch_add(1, std::memory_order_relaxed);
		};
	}

	static uint64 GetTexturesSamplingCachePublishSequence()
	{
		uint64 Sequence = 0;
		UE_AUTORTFM_OPEN
		{
			Sequence = GTexturesSamplingCachePublishSequence.load();
		};
		return Sequence;
	}

	static void SetTexturesSamplingCacheStale(const UMaterialInterface* Material, bool bStale, uint32 InputsGeneration)
	{
		const FObjectKey Key(Material);
		UE_AUTORTFM_OPEN
		{
			if (bStale || GNumStaleTexturesSamplingCaches.load(std::memory_order_relaxed) > 0)
			{
				FScopeLock Lock(&GStaleTexturesSamplingCachesLock);
				if (bStale)
				{
					GStaleTexturesSamplingCaches.Add(Key, InputsGeneration);
				}
				else
				{
					GStaleTexturesSamplingCaches.Remove(Key);
				}
				GNumStaleTexturesSamplingCaches.store(GStaleTexturesSamplingCaches.Num(), std::memory_order_relaxed);
			}
		};
	}

	/** The stale marker of Material: true and its inputs generation when its published cache is tracked as stale. */
	static bool FindTexturesSamplingCacheStaleState(const UMaterialInterface* Material, uint32& OutInputsGeneration)
	{
		const FObjectKey Key(Material);
		bool bFound = false;
		uint32 FoundGeneration = 0;
		UE_AUTORTFM_OPEN
		{
			if (GNumStaleTexturesSamplingCaches.load(std::memory_order_relaxed) > 0)
			{
				FScopeLock Lock(&GStaleTexturesSamplingCachesLock);
				if (const uint32* InputsGeneration = GStaleTexturesSamplingCaches.Find(Key))
				{
					bFound = true;
					FoundGeneration = *InputsGeneration;
				}
			}
		};
		OutInputsGeneration = FoundGeneration;
		return bFound;
	}

	/**
	 * Stale state of the last cache ComputeCachedTexturesSamplingInfo built on this thread. The stale marker of a material
	 * is only updated when its cache is published (under the cache write lock), so a reader never sees the marker of a
	 * cache that is not published yet.
	 */
	struct FComputedTexturesSamplingCacheState
	{
		const UMaterialInterface* Material = nullptr;
		uint32 InputsGeneration = 0;
		bool bStale = false;
	};
	static thread_local FComputedTexturesSamplingCacheState GLastComputedTexturesSamplingCacheState;

	static void RecordComputedTexturesSamplingCacheState(const UMaterialInterface* Material, bool bStale, uint32 InputsGeneration)
	{
		UE_AUTORTFM_OPEN
		{
			GLastComputedTexturesSamplingCacheState = FComputedTexturesSamplingCacheState{ Material, InputsGeneration, bStale };
		};
	}

	/** Called with the cache write lock of Material held, right after its cache built on this thread was published. */
	static void PublishComputedTexturesSamplingCacheState(const UMaterialInterface* Material)
	{
		bool bMatches = false;
		FComputedTexturesSamplingCacheState State;
		UE_AUTORTFM_OPEN
		{
			GTexturesSamplingCachePublishSequence.fetch_add(1);
			if (GLastComputedTexturesSamplingCacheState.Material == Material)
			{
				bMatches = true;
				State = GLastComputedTexturesSamplingCacheState;
				GLastComputedTexturesSamplingCacheState = FComputedTexturesSamplingCacheState();
			}
		};
		if (bMatches)
		{
			SetTexturesSamplingCacheStale(Material, State.bStale, State.InputsGeneration);
		}
	}

	/** Called instead of PublishComputedTexturesSamplingCacheState when the cache built on this thread is dropped unpublished. */
	static void DiscardComputedTexturesSamplingCacheState(const UMaterialInterface* Material)
	{
		UE_AUTORTFM_OPEN
		{
			if (GLastComputedTexturesSamplingCacheState.Material == Material)
			{
				GLastComputedTexturesSamplingCacheState = FComputedTexturesSamplingCacheState();
			}
		};
	}

	TSharedPtr<const FMaterialCachedTexturesSamplingInfo> GetCachedTexturesSamplingInfoWithStaleState(const UMaterialInterface* Material, FTexturesSamplingCacheStaleState& OutStaleState)
	{
		OutStaleState = FTexturesSamplingCacheStaleState();
		if (!Material)
		{
			return nullptr;
		}

		// The cache and its marker are published together under the cache write lock of Material, which cannot be taken from
		// here. Read the publish sequence and the marker on both sides of the cache read, and retry until neither changed:
		// any publish in between bumps the sequence, even one that leaves the marker as it was.
		TSharedPtr<const FMaterialCachedTexturesSamplingInfo> Cache;
		for (int32 Attempt = 0; Attempt < 8; ++Attempt)
		{
			const uint64 SequenceBefore = GetTexturesSamplingCachePublishSequence();
			uint32 GenerationBefore = 0;
			const bool bStaleBefore = FindTexturesSamplingCacheStaleState(Material, GenerationBefore);
			Cache = Material->GetCachedTexturesSamplingInfo();
			uint32 GenerationAfter = 0;
			const bool bStaleAfter = FindTexturesSamplingCacheStaleState(Material, GenerationAfter);
			const uint64 SequenceAfter = GetTexturesSamplingCachePublishSequence();
			if (SequenceBefore == SequenceAfter && bStaleBefore == bStaleAfter && GenerationBefore == GenerationAfter)
			{
				OutStaleState.bStale = bStaleAfter;
				OutStaleState.InputsGeneration = GenerationAfter;
				return Cache;
			}
		}

		// Still changing: treat the copy as stale so it is rebuilt at the next inputs change.
		OutStaleState.bStale = IsTexturesSamplingCacheStaleTrackingEnabled();
		OutStaleState.InputsGeneration = 0;
		return Cache;
	}

	void SetCopiedTexturesSamplingCacheStaleState(const UMaterialInterface* Destination, const FTexturesSamplingCacheStaleState& StaleState)
	{
		if (Destination)
		{
			UE_AUTORTFM_OPEN
			{
				GTexturesSamplingCachePublishSequence.fetch_add(1);
			};
			SetTexturesSamplingCacheStale(Destination, StaleState.bStale, StaleState.InputsGeneration);
		}
	}

	static bool IsTexturesSamplingCacheStale(const UMaterialInterface* Material)
	{
		uint32 InputsGeneration = 0;
		return FindTexturesSamplingCacheStaleState(Material, InputsGeneration);
	}

	/** True when the cache of Material is stale and its inputs changed since it was built. */
	static bool ShouldRefreshTexturesSamplingCache(const UMaterialInterface* Material)
	{
		if (!IsTexturesSamplingCacheRefreshEnabled())
		{
			return false;
		}

		uint32 BuiltGeneration = 0;
		return FindTexturesSamplingCacheStaleState(Material, BuiltGeneration) && BuiltGeneration != GetTexturesSamplingCacheInputsGeneration();
	}

	/**
	 * Drop entries of materials that were destroyed. Game thread only. Throttled: a full pass every 64 calls, or as soon as
	 * the map doubled since the last pass, so busy compile periods do not scan it for every result batch.
	 */
	static void PruneStaleTexturesSamplingCaches()
	{
		check(IsInGameThread());
		UE_AUTORTFM_OPEN
		{
			static int32 CallsSinceLastPrune = 0;
			static int32 NumAfterLastPrune = 0;

			const int32 NumNow = GNumStaleTexturesSamplingCaches.load(std::memory_order_relaxed);
			if (++CallsSinceLastPrune >= 64 || NumNow > FMath::Max(2 * NumAfterLastPrune, 64))
			{
				CallsSinceLastPrune = 0;

				FScopeLock Lock(&GStaleTexturesSamplingCachesLock);
				for (auto It = GStaleTexturesSamplingCaches.CreateIterator(); It; ++It)
				{
					if (!It.Key().ResolveObjectPtr())
					{
						It.RemoveCurrent();
					}
				}
				NumAfterLastPrune = GStaleTexturesSamplingCaches.Num();
				GNumStaleTexturesSamplingCaches.store(NumAfterLastPrune, std::memory_order_relaxed);
			}
		};
	}

	void OnTexturesSamplingCacheInputsChanged(TArrayView<UMaterialInterface* const> InMaterials)
	{
		BumpTexturesSamplingCacheInputsGeneration();

		if (!HasStaleTexturesSamplingCaches() || !IsInGameThread())
		{
			return;
		}

		// Pruned whether or not the refresh is enabled (entries are tracked either way), so entries of destroyed materials do
		// not accumulate.
		PruneStaleTexturesSamplingCaches();

		if (!IsTexturesSamplingCacheRefreshEnabled() || InMaterials.IsEmpty())
		{
			return;
		}

		TRACE_CPUPROFILER_EVENT_SCOPE(UMaterialInterface::RefreshStaleTexturesSamplingCaches);

		int32 NumRefreshed = 0;
		for (UMaterialInterface* Material : InMaterials)
		{
			if (Material && IsTexturesSamplingCacheStale(Material))
			{
				// GetCachedTexturesSamplingInfo rebuilds a stale cache whose inputs generation changed (bumped above).
				Material->GetCachedTexturesSamplingInfo();
				++NumRefreshed;
			}
		}

		UE_CLOGF(NumRefreshed > 0, LogMaterial, Verbose, "RefreshStaleMaterialSamplingCache: refreshed %d material texture sampling caches (%d candidates), %d still stale.",
			NumRefreshed, InMaterials.Num(), GetNumStaleTexturesSamplingCaches());
	}
}

bool UMaterialInterface::IsTexturesSamplingCacheGloballyEnabled()
{
	/* During cooking we do not need a cache, and we cannot relay on GetMaxShaderPlatformChecked
	 * It should be possible to cache the data during the cooking, but we have to do it for TargetPlatform */
	if (IsRunningCookCommandlet())
	{
		return false;
	}
	return UE::Private::GEnableTexturesSamplingStreamingCache || UStreamableRenderAsset::IsSimpleStreamableAssetManagerEnabled();
}

bool UMaterialInterface::CanCacheTexturesSamplingInfo() const
{
	return IsTexturesSamplingCacheGloballyEnabled();
}

TSharedPtr<FMaterialCachedTexturesSamplingInfo> UMaterialInterface::ComputeCachedTexturesSamplingInfo() const
{
	TRACE_CPUPROFILER_EVENT_SCOPE(UMaterialInterface::ComputeCachedTexturesSamplingInfo);

	check(IsInGameThread() || IsInParallelGameThread());

	TSharedPtr<FMaterialCachedTexturesSamplingInfo> Cache = MakeShared<FMaterialCachedTexturesSamplingInfo>();

	const EShaderPlatform ShaderPlatform = GShaderPlatformForFeatureLevel[GetRuntimeSwitchedFeatureLevel()];
	FMaterialCachedTexturesSamplingInfo::FShaderPlatformMapping& ShaderPlatformMapping = Cache->ShaderPlatformMapping;

	// TextureToInfoIndex dedups FTextureSamplingInfo entries across quality levels. CalculateTexturesSamplingInfo
	// is quality-level-independent so the same UTexture* always yields the same Info; keying dedup on the
	// texture pointer avoids the O(n^2) TArray::AddUnique walk for materials with many textures.
	TMap<const UTexture*, int32> TextureToInfoIndex;

	// Stale tracking (s.StreamableAssets.SimpleStreamableAssetManager.RefreshStaleMaterialSamplingCache): the cache is
	// stale when it was built from an incomplete game-thread shader map (GetUsedTextures returns an empty or partial list)
	// or while some textures were still compiling (their placeholder resource fails RenderResourceSupportsStreaming).
	const bool bTrackStaleInputs = UE::MaterialInterface::Private::IsTexturesSamplingCacheStaleTrackingEnabled();
	const uint32 InputsGeneration = UE::MaterialInterface::Private::GetTexturesSamplingCacheInputsGeneration();
	bool bStaleInputs = false;
	bool bMissingMaterialResource = false;

	for (EMaterialQualityLevel::Type QualityLevel = EMaterialQualityLevel::Low; QualityLevel < EMaterialQualityLevel::Num; QualityLevel = static_cast<EMaterialQualityLevel::Type>(QualityLevel + 1))
	{
		TArray<uint16>& Mapping = ShaderPlatformMapping.QualityMapping[QualityLevel];
		// Checked before the textures are gathered: a shader map completed in between (it can be set from the async loading
		// thread) must not make a list gathered from the incomplete map look complete.
		if (bTrackStaleInputs && !bStaleInputs)
		{
			if (const FMaterialResource* MaterialResource = GetMaterialResource(ShaderPlatform, QualityLevel))
			{
				bStaleInputs = !MaterialResource->GetGameThreadShaderMap() || !MaterialResource->IsGameThreadShaderMapComplete();
			}
			else
			{
				bMissingMaterialResource = true;
			}
		}

		TArray<UTexture*> Textures;
		GetUsedTextures(Textures, QualityLevel, ShaderPlatform);

		for (UTexture* Texture : Textures)
		{
			/* We will only cache the sampling information for Textures that support streaming
			 * to avoid timing issue instead of relying on dynamic IsStreamable that uses registration status of asset
			 * we will rely on RenderResourceSupportsStreaming that is based on asset properties
			 */
			if (!Texture->RenderResourceSupportsStreaming())
			{
#if WITH_EDITOR
				bStaleInputs |= bTrackStaleInputs && Texture->IsCompiling();
#endif
				continue;
			}

			int32 Index = INDEX_NONE;
			if (const int32* ExistingIndex = TextureToInfoIndex.Find(Texture))
			{
				Index = *ExistingIndex;
			}
			else
			{
				// A texture without texture streaming data (data never built, or sampled in a way the build cannot
				// measure, such as texture collection entries or Custom HLSL) keeps its default sampling scales.
				// Its density then evaluates to zero and GetStreamingRenderAssetPrimitiveInfo falls back to the
				// UV channel 0 density, so the texture is still registered for streaming.
				FTextureSamplingInfo Info{Texture};
				CalculateTexturesSamplingInfo(Texture, Info);
				Index = Cache->TextureSamplingInfos.Add(MoveTemp(Info));
				check(Index < TNumericLimits<uint16>::Max());
				TextureToInfoIndex.Add(Texture, Index);
			}

			Mapping.AddUnique(Index);
		}
	}

	// A quality level without a material resource yet (resources not created) contributes no textures. Treat the cache as
	// stale only when nothing was found at any quality level, so materials that simply have no texture are not rebuilt.
	bStaleInputs |= bMissingMaterialResource && Cache->TextureSamplingInfos.IsEmpty();

	// Applied by the caller when it publishes this cache (PublishComputedTexturesSamplingCacheState).
	UE::MaterialInterface::Private::RecordComputedTexturesSamplingCacheState(this, bStaleInputs, InputsGeneration);
	return Cache;
}

#if WITH_EDITOR
namespace UE::MaterialInterface::Private
{
	/**
	 * Whether the texture sampling info of Material cannot be computed now, because its shader maps are pending, cancelled by an edit or
	 * waiting for their derived data update (only known on the game thread). Computing it would block on, or recache, those shader maps;
	 * the tracker rebuilds the info once they are done.
	 */
	static bool AreTexturesSamplingInfoShaderMapsPending(const UMaterialInterface& Material)
	{
		bool bPending = false;
		UE_AUTORTFM_OPEN
		{
			bPending = IsInGameThread() ? Material.HasPendingShaderMaps() : UE::Materials::GetMaterialBuildHost().AsyncCache_HasPendingDependency(Material);
		};
		return bPending;
	}
}
#endif

void UMaterialInterface::CacheTexturesSamplingInfo()
{
	if (!CanCacheTexturesSamplingInfo())
	{
		return;
	}

	/* Rebuilding the cache walks GetUsedTextures + CalculateTexturesSamplingInfo, which are only safe on
	 * GT/parallel-GT. This can legitimately be reached from other threads, for example the async loading
	 * thread. On those threads, drop the now-stale cache and let GetCachedTexturesSamplingInfo lazily
	 * rebuild it on first game-thread use. */
	if (!(IsInGameThread() || IsInParallelGameThread()))
	{
		UE::TWriteScopeLock<FCacheRWLock> WriteLock(CachedTexturesSamplingInfoLock);
		CachedTexturesSamplingInfo.Reset();
		return;
	}

#if WITH_EDITOR
	// GetUsedTextures would block on the pending shader maps, the tracker caches the info once they are done instead.
	// The parallel game thread cannot defer, so keep the current cache: an interface with pending shader maps got its empty one when
	// it deferred on the game thread, which the tracker rebuilds once they are done. Not reset, as workers reading a missing cache
	// skip the material's textures and ensure. One that never deferred (e.g. a dynamic instance created here) gets an empty one.
	// In the open: dynamic instances update this inside AutoRTFM transactions (Verse), and an instance a transaction rolls back
	// leaves a deferred entry for a destroyed object, which the tracker drops.
	bool bDeferred = false;
	bool bKeepCurrent = false;
	UE_AUTORTFM_OPEN
	{
		bDeferred = UE::Materials::GetMaterialBuildHost().AsyncCache_DeferShaderMapDerivedData(*this, &bKeepCurrent);
	};
	if (bDeferred)
	{
		return;
	}
	if (bKeepCurrent)
	{
		CacheEmptyTexturesSamplingInfo(EEmptyTexturesSamplingInfo::OnlyIfMissing);
		return;
	}
#endif

	// Compute outside the lock; holding the write lock across GetUsedTextures would stall every reader.
	TSharedPtr<FMaterialCachedTexturesSamplingInfo> NewCache = ComputeCachedTexturesSamplingInfo();

	UE::TWriteScopeLock<FCacheRWLock> WriteLock(CachedTexturesSamplingInfoLock);
	CachedTexturesSamplingInfo = MoveTemp(NewCache);
	UE::MaterialInterface::Private::PublishComputedTexturesSamplingCacheState(this);
}

#if WITH_EDITOR
void UMaterialInterface::CacheEmptyTexturesSamplingInfo(EEmptyTexturesSamplingInfo Mode)
{
	if (!CanCacheTexturesSamplingInfo())
	{
		return;
	}

	// Empty rather than reset: readers off the game thread treat a missing cache as an error, and readers on it would rebuild it
	// from the incomplete shader maps.
	UE::TWriteScopeLock<FCacheRWLock> WriteLock(CachedTexturesSamplingInfoLock);
	if (Mode == EEmptyTexturesSamplingInfo::OnlyIfMissing && CachedTexturesSamplingInfo)
	{
		return;
	}
	CachedTexturesSamplingInfo = MakeShared<FMaterialCachedTexturesSamplingInfo>();
	// Marked stale like any cache built from incomplete inputs, so the stale refresh rebuilds it should the tracker not.
	UE::MaterialInterface::Private::FTexturesSamplingCacheStaleState StaleState;
	StaleState.bStale = true;
	StaleState.InputsGeneration = UE::MaterialInterface::Private::GetTexturesSamplingCacheInputsGeneration();
	UE::MaterialInterface::Private::SetCopiedTexturesSamplingCacheStaleState(this, StaleState);
}
#endif

TSharedPtr<const FMaterialCachedTexturesSamplingInfo> UMaterialInterface::GetCachedTexturesSamplingInfo() const
{
	// Cache disabled via cvar or in a cook commandlet. Callers tolerate null -- typically by omitting the
	// material from their OutStreamableRenderAssets report, gated with a once-only ensure at the callsite.
	if (!CanCacheTexturesSamplingInfo())
	{
		return nullptr;
	}

	// Fast path: cache already populated. Copy the shared pointer out under the read lock and return.
	// Stale refresh (s.StreamableAssets.SimpleStreamableAssetManager.RefreshStaleMaterialSamplingCache): the cache was
	// built from incomplete inputs (shader map or textures still compiling) and those inputs changed since. Rebuild it
	// so the primitive being registered gathers the complete texture list. GT/parallel-GT only. The stale marker is
	// read under the same lock its writers hold when they publish a cache, so the pair is consistent.
	const bool bCanRefresh = IsInGameThread() || IsInParallelGameThread();
	TSharedPtr<const FMaterialCachedTexturesSamplingInfo> ExistingCache;
	bool bShouldRefresh = false;
	{
		UE::TReadScopeLock<FCacheRWLock> ReadLock(CachedTexturesSamplingInfoLock);
		ExistingCache = CachedTexturesSamplingInfo;
		bShouldRefresh = ExistingCache && bCanRefresh && UE::MaterialInterface::Private::ShouldRefreshTexturesSamplingCache(this);
	}
#if WITH_EDITOR
	bShouldRefresh = bShouldRefresh && !UE::MaterialInterface::Private::AreTexturesSamplingInfoShaderMapsPending(*this);
#endif

	if (ExistingCache)
	{
		if (bShouldRefresh)
		{
			TSharedPtr<FMaterialCachedTexturesSamplingInfo> RefreshedCache = ComputeCachedTexturesSamplingInfo();

			UE::TWriteScopeLock<FCacheRWLock> WriteLock(CachedTexturesSamplingInfoLock);
			// Another publish (a parameter change, or a parallel refresh) may have replaced the cache while this one was
			// computing: keep the newer one rather than overwriting it with a result built from the older state. A reset
			// (CacheTexturesSamplingInfo off the game thread) leaves no cache: publish this one rather than return null.
			if (CachedTexturesSamplingInfo.Get() == ExistingCache.Get() || !CachedTexturesSamplingInfo)
			{
				CachedTexturesSamplingInfo = MoveTemp(RefreshedCache);
				UE::MaterialInterface::Private::PublishComputedTexturesSamplingCacheState(this);
			}
			else
			{
				UE::MaterialInterface::Private::DiscardComputedTexturesSamplingCacheState(this);
			}
			return CachedTexturesSamplingInfo;
		}
		return ExistingCache;
	}

	// Slow path: populate on demand. Populating walks GetUsedTextures + CalculateTexturesSamplingInfo,
	// which are safe on GT/parallel-GT but not on a generic worker. A worker that arrives here before
	// PostLoad / UpdateCachedData has proactively populated the cache falls through to nullptr and
	// the caller omits this material from its streaming report.
	if (!(IsInGameThread() || IsInParallelGameThread()))
	{
		return nullptr;
	}

#if WITH_EDITOR
	// The textures are not known while the shader maps are pending after PostLoad, and computing them would block on those (see
	// FinishPendingShaderMaps). Report none without caching it; publication recreates the affected primitives' render state.
	// Refreshing existing static level streaming records is a separate follow-up, not guaranteed by render-state recreation.
	if (UE::MaterialInterface::Private::AreTexturesSamplingInfoShaderMapsPending(*this))
	{
		static const TSharedPtr<const FMaterialCachedTexturesSamplingInfo> EmptyInfo = MakeShared<FMaterialCachedTexturesSamplingInfo>();
		return EmptyInfo;
	}
#endif

	TSharedPtr<FMaterialCachedTexturesSamplingInfo> NewCache = ComputeCachedTexturesSamplingInfo();

	// Double-check-locked publish. A parallel-GT caller may have populated while we computed; in that
	// case keep the existing cache and discard the one we just built.
	UE::TWriteScopeLock<FCacheRWLock> WriteLock(CachedTexturesSamplingInfoLock);
	if (!CachedTexturesSamplingInfo)
	{
		CachedTexturesSamplingInfo = MoveTemp(NewCache);
		UE::MaterialInterface::Private::PublishComputedTexturesSamplingCacheState(this);
	}
	else
	{
		UE::MaterialInterface::Private::DiscardComputedTexturesSamplingCacheState(this);
	}
	return CachedTexturesSamplingInfo;
}

bool UMaterialInterface::CalculateTexturesSamplingInfo(UTexture* Texture, FTextureSamplingInfo& OutTextureSamplingInfo) const
{
	OutTextureSamplingInfo = FTextureSamplingInfo(Texture);
	return AccumulateTextureSamplingScales(Texture->GetFName(), OutTextureSamplingInfo);
}

bool UMaterialInterface::AccumulateTextureSamplingScales(FName TextureName, FTextureSamplingInfo& InOutTextureSamplingInfo) const
{
	int32 LowerIndex = INDEX_NONE;
	int32 UpperIndex = INDEX_NONE;

	bool bIsSampled = false;

	if (FindTextureStreamingDataIndexRange(TextureName, LowerIndex, UpperIndex))
	{
		for (int32 Index = LowerIndex; Index <= UpperIndex; ++Index)
		{
			const FMaterialTextureInfo& Info = TextureStreamingData[Index];

			// Reject non-finite or non-positive sampling scales at source. NaN propagating into
			// ChannelMinSamplingScale would make FTextureSamplingInfo::operator==(default) report
			// distinct for every copy (NaN != NaN bitwise). A zero or near-zero scale would survive
			// IsFinite but produce divide-by-zero (LocalUVDensities[i] / 0.0f -> +Inf) inside
			// FTextureSamplingInfo::GetTextureDensity, tainting Info.TexelFactor with Inf and
			// failing the checkSlow in FMaterialCachedTexturesSamplingInfo::GetStreamingRenderAssetPrimitiveInfo.
			// FMaterialTextureInfo::IsValid() covers SamplingScale > UE_SMALL_NUMBER and also rejects a
			// UV channel index that would land outside ChannelMinSamplingScale.
			if (!Info.IsValid() || !FMath::IsFinite(Info.SamplingScale))
			{
				continue;
			}

			float& ChannelMinSamplingScale = InOutTextureSamplingInfo.ChannelMinSamplingScale[Info.UVChannelIndex];
			ChannelMinSamplingScale = FMath::Min<float>(Info.SamplingScale, ChannelMinSamplingScale);
			bIsSampled = true;
		}
	}
	return bIsSampled;
}

#if WITH_EDITOR
void UMaterialInterface::SetMarkTextureAsEditorStreamingPool(bool bInMarkAsEditorStreamingPool)
{
	TArray<UTexture*> Textures;
	GetUsedTextures(Textures);

	for (UTexture* Texture : Textures)
	{
		Texture->bMarkAsEditorStreamingPool = bInMarkAsEditorStreamingPool;
	}
}
#endif

FString UMaterialInterface::GetUsageName(EMaterialUsage Usage)
{
	FString UsageName;
	switch (Usage)
	{
	case MATUSAGE_SkeletalMesh: UsageName = TEXT("SkeletalMesh"); break;
	case MATUSAGE_ParticleSprites: UsageName = TEXT("ParticleSprites"); break;
	case MATUSAGE_BeamTrails: UsageName = TEXT("BeamTrails"); break;
	case MATUSAGE_MeshParticles: UsageName = TEXT("MeshParticles"); break;
	case MATUSAGE_NiagaraSprites: UsageName = TEXT("NiagaraSprites"); break;
	case MATUSAGE_NiagaraRibbons: UsageName = TEXT("NiagaraRibbons"); break;
	case MATUSAGE_NiagaraMeshParticles: UsageName = TEXT("NiagaraMeshParticles"); break;
	case MATUSAGE_StaticLighting: UsageName = TEXT("StaticLighting"); break;
	case MATUSAGE_MorphTargets: UsageName = TEXT("MorphTargets"); break;
	case MATUSAGE_SplineMesh: UsageName = TEXT("SplineMeshes"); break;
	case MATUSAGE_InstancedStaticMeshes: UsageName = TEXT("InstancedStaticMeshes"); break;
	case MATUSAGE_GeometryCollections: UsageName = TEXT("GeometryCollections"); break;
	case MATUSAGE_Clothing: UsageName = TEXT("Clothing"); break;
	case MATUSAGE_GeometryCache: UsageName = TEXT("GeometryCache"); break;
	case MATUSAGE_Water: UsageName = TEXT("Water"); break;
	case MATUSAGE_HairStrands: UsageName = TEXT("HairStrands"); break;
	case MATUSAGE_LidarPointCloud: UsageName = TEXT("LidarPointCloud"); break;
	case MATUSAGE_VirtualHeightfieldMesh: UsageName = TEXT("VirtualHeightfieldMesh"); break;
	case MATUSAGE_Nanite: UsageName = TEXT("Nanite"); break;
	case MATUSAGE_Voxels: UsageName = TEXT("Voxels"); break;
	case MATUSAGE_Curves: UsageName = TEXT("Curves"); break;
	case MATUSAGE_NaniteAssemblies: UsageName = TEXT("NaniteAssemblies"); break;
	case MATUSAGE_GridSampleGrass: UsageName = TEXT("GridSampleGrass"); break;
	case MATUSAGE_VolumetricCloud: UsageName = TEXT("VolumetricCloud"); break;
	case MATUSAGE_HeterogeneousVolumes: UsageName = TEXT("HeterogeneousVolumes"); break;
	case MATUSAGE_StaticMesh: UsageName = TEXT("StaticMesh"); break;
	case MATUSAGE_EditorCompositing: UsageName = TEXT("EditorCompositing"); break;
	case MATUSAGE_NeuralNetworks: UsageName = TEXT("NeuralNetworks"); break;
	case MATUSAGE_MeshDeformer: UsageName = TEXT("MeshDeformer"); break;
	case MATUSAGE_InstancedSkinnedMesh: UsageName = TEXT("InstancedSkinnedMesh"); break;
	default: UE_LOGF(LogMaterial, Fatal, "Unknown material usage: %u", (int32)Usage);
	};
	return UsageName;
}

bool UMaterialInterface::CheckMaterialUsage(EMaterialUsage Usage)
{
	check(IsInGameThread());
	return SetMaterialUsage(Usage);
}

bool UMaterialInterface::CheckMaterialUsage_Concurrent(EMaterialUsage Usage) const
{
	const uint32 UsageFlagBit = (1u << Usage);

	bool bUsageSetSuccessfully = false;
	if (NeedsSetMaterialUsage_Concurrent(bUsageSetSuccessfully, Usage))
	{
		if (IsInGameThread())
		{
			bUsageSetSuccessfully = const_cast<UMaterialInterface*>(this)->CheckMaterialUsage(Usage);
		}
		else
		{
			const uint32 PrevCacheMissMask = std::atomic_fetch_or(&UsageFlagCacheMiss, UsageFlagBit);
			if ((PrevCacheMissMask & UsageFlagBit) == 0u)
			{
				struct FCallSMU
				{
					UMaterialInterface* Material;
					EMaterialUsage Usage;

					FCallSMU(UMaterialInterface* InMaterial, EMaterialUsage InUsage)
						: Material(InMaterial)
						, Usage(InUsage)
					{
					}

					void Task()
					{
						Material->CheckMaterialUsage(Usage);
					}
				};
				UE_LOGF(LogMaterial, Log, "Had to pass SMU back to game thread. Please fix material usage flag %ls on %ls", *GetUsageName(Usage), *GetPathNameSafe(this));

				TSharedRef<FCallSMU, ESPMode::ThreadSafe> CallSMU = MakeShareable(new FCallSMU(const_cast<UMaterialInterface*>(this), Usage));

				DECLARE_CYCLE_STAT(TEXT("FSimpleDelegateGraphTask.CheckMaterialUsage"),
					STAT_FSimpleDelegateGraphTask_CheckMaterialUsage,
					STATGROUP_TaskGraphTasks);

				FSimpleDelegateGraphTask::CreateAndDispatchWhenReady(
					FSimpleDelegateGraphTask::FDelegate::CreateThreadSafeSP(CallSMU, &FCallSMU::Task),
					GET_STATID(STAT_FSimpleDelegateGraphTask_CheckMaterialUsage), NULL, ENamedThreads::GameThread_Local
				);
			}
		}
	}
	else if ((UsageFlagCacheMiss.load(std::memory_order_relaxed) & UsageFlagBit) != 0u)
	{
		std::atomic_fetch_and(&UsageFlagCacheMiss, ~UsageFlagBit);
	}

	return bUsageSetSuccessfully;
}

bool UMaterialInterface::NeedsSetMaterialUsage_Concurrent(bool& bOutHasUsage, EMaterialUsage Usage) const
{
	bOutHasUsage = false;

	// Material usage is only relevant for materials that can be applied onto a mesh / use with different vertex factories.
	UMaterial const* BaseMaterial = GetMaterial_Concurrent();
	if (BaseMaterial == nullptr)
	{
		return false;
	}

	const EMaterialDomain MaterialDomain = BaseMaterial->MaterialDomain;
	if (MaterialDomain != MD_Surface && MaterialDomain != MD_DeferredDecal && MaterialDomain != MD_Volume && MaterialDomain != MD_UI)
	{
		// Usage flags are never set automatically for other domains, but they can still be applied onto meshes (eg Light Function
		// and Post Process materials in the material editor preview and thumbnails), so report the flags the material already has.
		bOutHasUsage = GetUsageByFlag(Usage);
		return false;
	}

	// Check that the material has been flagged for use with the given usage flag.
	if (!GetUsageByFlag(Usage) && !BaseMaterial->bUsedAsSpecialEngineMaterial)
	{
		const uint32 UsageFlagBit = (1u << Usage);
		if ((UsageFlagWarnings & UsageFlagBit) == 0)
		{
			// This will be overwritten later by SetMaterialUsage, since we are saying that it needs to be called with the return value
			return true;
		}
		else
		{
			// We have already warned about this, so we aren't going to warn or compile or set anything this time
			return false;
		}
	}
	
	bOutHasUsage = true;
	return false;
}

#undef LOCTEXT_NAMESPACE 
