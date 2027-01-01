// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreMinimal.h"
#include "Async/TransactionallySafeMutex.h"
#include "Async/UniqueLock.h"
#include "MaterialQualityLevel.h"
#include "Materials/MaterialOverrideNanite.h"
#include "UObject/ObjectMacros.h"
#include "Misc/Guid.h"
#include "Materials/MaterialInterface.h"
#include "Materials/MaterialInstanceBasePropertyOverrides.h"
#include "RHIDefinitions.h"

#include "MaterialInstance.generated.h"

#define UE_API RENDERASSETS_API

class ITargetPlatform;
class UFont;
class UMaterialCacheField;
class UMaterialInstanceEditorOnlyData;
class UMaterialParameterCollection;
class URuntimeVirtualTexture;
class USparseVolumeTexture;
class USubsurfaceProfile;
class UTexture;
class UTextureCollection;
class UToonProfile;

//
// Forward declarations.
//
class FMaterialShaderMap;
class FMaterialShaderMapId;
class FMaterialUpdateContext;
class FSHAHash;

namespace UE::Materials::Private
{
	struct FMaterialInstanceBuildAccess;
	struct FMaterialBuildEngineFixups;
	struct FMaterialInstanceCookAccess;
}

/** Editable scalar parameter. */

USTRUCT()
struct FScalarParameterAtlasInstanceData
{
	GENERATED_BODY()
public:
	UPROPERTY()
	bool bIsUsedAsAtlasPosition;

	UPROPERTY()
	TSoftObjectPtr<UObject> Curve;

	UPROPERTY()
	TSoftObjectPtr<UObject> Atlas;

	bool operator==(const FScalarParameterAtlasInstanceData& Other) const
	{
		return
			bIsUsedAsAtlasPosition == Other.bIsUsedAsAtlasPosition &&
			Curve == Other.Curve &&
			Atlas == Other.Atlas;
	}
	bool operator!=(const FScalarParameterAtlasInstanceData& Other) const
	{
		return !((*this) == Other);
	}

	FScalarParameterAtlasInstanceData()
		: bIsUsedAsAtlasPosition(false)
	{
	}
};

USTRUCT(BlueprintType)
struct FScalarParameterValue
{
	GENERATED_USTRUCT_BODY()

#if WITH_EDITORONLY_DATA
	UPROPERTY()
	FName ParameterName_DEPRECATED;

	UPROPERTY()
	FScalarParameterAtlasInstanceData AtlasData;
#endif

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category=ScalarParameterValue)
	FMaterialParameterInfo ParameterInfo;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category=ScalarParameterValue)
	float ParameterValue;

	UPROPERTY()
	FGuid ExpressionGUID;

	explicit FScalarParameterValue(const FMaterialParameterInfo& InParameterInfo = FMaterialParameterInfo(), float InValue = 0.0f, const FScalarParameterAtlasInstanceData& InAtlasData = FScalarParameterAtlasInstanceData())
		: ParameterInfo(InParameterInfo), ParameterValue(InValue)
	{
#if WITH_EDITORONLY_DATA
		AtlasData = InAtlasData;
#endif
	}

	bool IsOverride() const { return true; }

	bool IsValid() const { return true; }

	bool operator==(const FScalarParameterValue& Other) const
	{
		return
			ParameterInfo == Other.ParameterInfo &&
			ParameterValue == Other.ParameterValue &&
			ExpressionGUID == Other.ExpressionGUID;
	}
	bool operator!=(const FScalarParameterValue& Other) const
	{
		return !((*this) == Other);
	}
	
	typedef float ValueType;
	static ValueType GetValue(const FScalarParameterValue& Parameter) { return Parameter.ParameterValue; }

	UE_API void GetValue(FMaterialParameterMetadata& OutResult) const;
};

/** Editable vector parameter. */
USTRUCT(BlueprintType)
struct FVectorParameterValue
{
	GENERATED_USTRUCT_BODY()
		
#if WITH_EDITORONLY_DATA
	UPROPERTY()
	FName ParameterName_DEPRECATED;
#endif

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category=VectorParameterValue)
	FMaterialParameterInfo ParameterInfo;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category=VectorParameterValue)
	FLinearColor ParameterValue;

	UPROPERTY()
	FGuid ExpressionGUID;

	explicit FVectorParameterValue(const FMaterialParameterInfo& InParameterInfo = FMaterialParameterInfo(), const FLinearColor& InValue = FLinearColor(ForceInit))
		: ParameterInfo(InParameterInfo), ParameterValue(InValue)
	{
	}

	bool IsOverride() const { return true; }

	bool IsValid() const { return true; }

	bool operator==(const FVectorParameterValue& Other) const
	{
		return
			ParameterInfo == Other.ParameterInfo &&
			ParameterValue == Other.ParameterValue &&
			ExpressionGUID == Other.ExpressionGUID;
	}
	bool operator!=(const FVectorParameterValue& Other) const
	{
		return !((*this) == Other);
	}
	
	typedef FLinearColor ValueType;
	static ValueType GetValue(const FVectorParameterValue& Parameter) { return Parameter.ParameterValue; }

	void GetValue(FMaterialParameterMetadata& OutResult) const
	{
		OutResult.Value = ParameterValue;
#if WITH_EDITORONLY_DATA
		OutResult.ExpressionGuid = ExpressionGUID;
#endif
	}
};

/** Editable vector parameter. */
USTRUCT(BlueprintType)
struct FDoubleVectorParameterValue
{
	GENERATED_USTRUCT_BODY()

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = VectorParameterValue)
	FMaterialParameterInfo ParameterInfo;

	// LWC_TODO: Blueprint?
	UPROPERTY(EditAnywhere, Category = VectorParameterValue)
	FVector4d ParameterValue;

	UPROPERTY()
	FGuid ExpressionGUID;

	explicit FDoubleVectorParameterValue(const FMaterialParameterInfo& InParameterInfo = FMaterialParameterInfo(), const FVector4d& InValue = FVector4d(0.f, 0.f, 0.f, 1.f))
		: ParameterInfo(InParameterInfo), ParameterValue(InValue)
	{
	}

	bool IsOverride() const { return true; }

	bool IsValid() const { return true; }

	bool operator==(const FDoubleVectorParameterValue& Other) const
	{
		return
			ParameterInfo == Other.ParameterInfo &&
			ParameterValue == Other.ParameterValue &&
			ExpressionGUID == Other.ExpressionGUID;
	}
	bool operator!=(const FDoubleVectorParameterValue& Other) const
	{
		return !((*this) == Other);
	}

	typedef FVector4d ValueType;
	static ValueType GetValue(const FDoubleVectorParameterValue& Parameter) { return Parameter.ParameterValue; }

	void GetValue(FMaterialParameterMetadata& OutResult) const
	{
		OutResult.Value = ParameterValue;
#if WITH_EDITORONLY_DATA
		OutResult.ExpressionGuid = ExpressionGUID;
#endif
	}
};

/** Editable texture parameter. */
USTRUCT(BlueprintType)
struct FTextureParameterValue
{
	GENERATED_USTRUCT_BODY()

#if WITH_EDITORONLY_DATA
	UPROPERTY()
	FName ParameterName_DEPRECATED;
#endif

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category=TextureParameterValue)
	FMaterialParameterInfo ParameterInfo;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category=TextureParameterValue)
	TObjectPtr<class UTexture> ParameterValue;

	UPROPERTY()
	FGuid ExpressionGUID;

	explicit FTextureParameterValue(const FMaterialParameterInfo& InParameterInfo = FMaterialParameterInfo(), class UTexture* InValue = nullptr)
		: ParameterInfo(InParameterInfo), ParameterValue(InValue)
	{
	}

	bool IsOverride() const { return true; }

	bool IsValid() const { return GetValue(*this) != nullptr; }

	bool operator==(const FTextureParameterValue& Other) const
	{
		return
			ParameterInfo == Other.ParameterInfo &&
			ParameterValue == Other.ParameterValue &&
			ExpressionGUID == Other.ExpressionGUID;
	}
	bool operator!=(const FTextureParameterValue& Other) const
	{
		return !((*this) == Other);
	}

	typedef const UTexture* ValueType;
	static ValueType GetValue(const FTextureParameterValue& Parameter) { return Parameter.ParameterValue; }

	void GetValue(FMaterialParameterMetadata& OutResult) const
	{
		OutResult.Value = ParameterValue;
#if WITH_EDITORONLY_DATA
		OutResult.ExpressionGuid = ExpressionGUID;
#endif
	}
};

// The parameter value types below moved from Engine. ScriptPackage=Engine keeps their script paths from before the move.

/** Editable texture collection parameter. */
USTRUCT(BlueprintType, ScriptPackage=Engine)
struct FTextureCollectionParameterValue
{
	GENERATED_USTRUCT_BODY()

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = TextureCollectionParameterValue)
	FMaterialParameterInfo ParameterInfo;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = TextureCollectionParameterValue)
	TObjectPtr<UTextureCollection> ParameterValue;

	UPROPERTY()
	FGuid ExpressionGUID;

	explicit FTextureCollectionParameterValue(const FMaterialParameterInfo& InParameterInfo = FMaterialParameterInfo(), UTextureCollection* InValue = nullptr)
		: ParameterInfo(InParameterInfo)
		, ParameterValue(InValue)
	{
	}

	bool IsOverride() const { return true; }

	bool IsValid() const { return GetValue(*this) != nullptr; }

	bool operator==(const FTextureCollectionParameterValue& Other) const
	{
		return
			ParameterInfo == Other.ParameterInfo &&
			ParameterValue == Other.ParameterValue &&
			ExpressionGUID == Other.ExpressionGUID;
	}

	bool operator!=(const FTextureCollectionParameterValue& Other) const
	{
		return !((*this) == Other);
	}

	typedef const UTextureCollection* ValueType;
	static ValueType GetValue(const FTextureCollectionParameterValue& Parameter) { return Parameter.ParameterValue; }

	void GetValue(FMaterialParameterMetadata& OutResult) const
	{
		OutResult.Value = ParameterValue;
#if WITH_EDITORONLY_DATA
		OutResult.ExpressionGuid = ExpressionGUID;
#endif
	}
};

/** Editable parameter collection parameter. */
USTRUCT(BlueprintType, ScriptPackage=Engine)
struct FParameterCollectionParameterValue
{
	GENERATED_USTRUCT_BODY()

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = ParameterCollectionParameterValue)
	FMaterialParameterInfo ParameterInfo;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = ParameterCollectionParameterValue)
	TObjectPtr<UMaterialParameterCollection> ParameterValue;

	UPROPERTY()
	FGuid ExpressionGUID;

	explicit FParameterCollectionParameterValue(const FMaterialParameterInfo& InParameterInfo = FMaterialParameterInfo(), UMaterialParameterCollection* InValue = nullptr)
		: ParameterInfo(InParameterInfo)
		, ParameterValue(InValue)
	{
	}

	bool IsOverride() const { return true; }

	bool IsValid() const { return GetValue(*this) != nullptr; }

	bool operator==(const FParameterCollectionParameterValue& Other) const
	{
		return
			ParameterInfo == Other.ParameterInfo &&
			ParameterValue == Other.ParameterValue &&
			ExpressionGUID == Other.ExpressionGUID;
	}

	bool operator!=(const FParameterCollectionParameterValue& Other) const
	{
		return !((*this) == Other);
	}

	typedef const UMaterialParameterCollection* ValueType;
	static ValueType GetValue(const FParameterCollectionParameterValue& Parameter) { return Parameter.ParameterValue; }

	void GetValue(FMaterialParameterMetadata& OutResult) const
	{
		OutResult.Value = ParameterValue;
#if WITH_EDITORONLY_DATA
		OutResult.ExpressionGuid = ExpressionGUID;
#endif
	}
};

/** Editable runtime virtual texture parameter. */
USTRUCT(BlueprintType, ScriptPackage=Engine)
struct FRuntimeVirtualTextureParameterValue
{
	GENERATED_USTRUCT_BODY()

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = RuntimeVirtualTextureParameterValue)
	FMaterialParameterInfo ParameterInfo;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = RuntimeVirtualTextureParameterValue)
	TObjectPtr<class URuntimeVirtualTexture> ParameterValue;

	UPROPERTY()
	FGuid ExpressionGUID;

	explicit FRuntimeVirtualTextureParameterValue(const FMaterialParameterInfo& InParameterInfo = FMaterialParameterInfo(), class URuntimeVirtualTexture* InValue = nullptr)
		: ParameterInfo(InParameterInfo)
		, ParameterValue(InValue)
	{
	}

	bool IsOverride() const { return true; }

	bool IsValid() const { return GetValue(*this) != nullptr; }

	bool operator==(const FRuntimeVirtualTextureParameterValue& Other) const
	{
		return
			ParameterInfo == Other.ParameterInfo &&
			ParameterValue == Other.ParameterValue &&
			ExpressionGUID == Other.ExpressionGUID;
	}

	bool operator!=(const FRuntimeVirtualTextureParameterValue& Other) const
	{
		return !((*this) == Other);
	}

	typedef const URuntimeVirtualTexture* ValueType;
	static ValueType GetValue(const FRuntimeVirtualTextureParameterValue& Parameter) { return Parameter.ParameterValue; }

	void GetValue(FMaterialParameterMetadata& OutResult) const
	{
		OutResult.Value = ParameterValue;
#if WITH_EDITORONLY_DATA
		OutResult.ExpressionGuid = ExpressionGUID;
#endif
	}
};

USTRUCT(ScriptPackage=Engine)
struct FMaterialCacheFieldParameterValue
{
	GENERATED_USTRUCT_BODY()

	UPROPERTY()
	FMaterialParameterInfo ParameterInfo;

	UPROPERTY()
	TObjectPtr<class UMaterialCacheField> ParameterValue;

	UPROPERTY()
	FGuid ExpressionGUID;

	explicit FMaterialCacheFieldParameterValue(const FMaterialParameterInfo& InParameterInfo = FMaterialParameterInfo(), class UMaterialCacheField* InValue = nullptr)
		: ParameterInfo(InParameterInfo)
		, ParameterValue(InValue)
	{
	}

	bool IsOverride() const { return true; }

	bool IsValid() const { return GetValue(*this) != nullptr; }

	bool operator==(const FMaterialCacheFieldParameterValue& Other) const
	{
		return
			ParameterInfo == Other.ParameterInfo &&
			ParameterValue == Other.ParameterValue &&
			ExpressionGUID == Other.ExpressionGUID;
	}

	bool operator!=(const FMaterialCacheFieldParameterValue& Other) const
	{
		return !((*this) == Other);
	}

	typedef const UMaterialCacheField* ValueType;
	static ValueType GetValue(const FMaterialCacheFieldParameterValue& Parameter) { return Parameter.ParameterValue; }

	void GetValue(FMaterialParameterMetadata& OutResult) const
	{
		OutResult.Value = ParameterValue;
#if WITH_EDITORONLY_DATA
		OutResult.ExpressionGuid = ExpressionGUID;
#endif
	}
};

/** Editable sparse volume texture parameter. */
USTRUCT(BlueprintType, ScriptPackage=Engine)
struct FSparseVolumeTextureParameterValue
{
	GENERATED_USTRUCT_BODY()

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = RuntimeVirtualTextureParameterValue)
	FMaterialParameterInfo ParameterInfo;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = RuntimeVirtualTextureParameterValue)
	TObjectPtr<class USparseVolumeTexture> ParameterValue;

	UPROPERTY()
	FGuid ExpressionGUID;

	explicit FSparseVolumeTextureParameterValue(const FMaterialParameterInfo& InParameterInfo = FMaterialParameterInfo(), class USparseVolumeTexture* InValue = nullptr)
		: ParameterInfo(InParameterInfo)
		, ParameterValue(InValue)
	{
	}

	bool IsOverride() const { return true; }

	bool IsValid() const { return GetValue(*this) != nullptr; }

	bool operator==(const FSparseVolumeTextureParameterValue& Other) const
	{
		return
			ParameterInfo == Other.ParameterInfo &&
			ParameterValue == Other.ParameterValue &&
			ExpressionGUID == Other.ExpressionGUID;
	}

	bool operator!=(const FSparseVolumeTextureParameterValue& Other) const
	{
		return !((*this) == Other);
	}

	typedef const USparseVolumeTexture* ValueType;
	static ValueType GetValue(const FSparseVolumeTextureParameterValue& Parameter) { return Parameter.ParameterValue; }

	void GetValue(FMaterialParameterMetadata& OutResult) const
	{
		OutResult.Value = ParameterValue;
#if WITH_EDITORONLY_DATA
		OutResult.ExpressionGuid = ExpressionGUID;
#endif
	}
};

/** Editable font parameter. */
USTRUCT(BlueprintType, ScriptPackage=Engine)
struct FFontParameterValue
{
	GENERATED_USTRUCT_BODY()

#if WITH_EDITORONLY_DATA
	UPROPERTY()
	FName ParameterName_DEPRECATED;
#endif

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = FontParameterValue)
	FMaterialParameterInfo ParameterInfo;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = FontParameterValue)
	TObjectPtr<class UFont> FontValue;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = FontParameterValue)
	int32 FontPage;

	UPROPERTY()
	FGuid ExpressionGUID;

	explicit FFontParameterValue(const FMaterialParameterInfo& InParameterInfo = FMaterialParameterInfo(), class UFont* InFont = nullptr, int32 InPage = 0)
		: ParameterInfo(InParameterInfo)
		, FontValue(InFont)
		, FontPage(InPage)
	{
	}

	bool IsOverride() const { return true; }

	bool IsValid() const { return GetValue(*this) != nullptr; }

	bool operator==(const FFontParameterValue& Other) const
	{
		return
			ParameterInfo == Other.ParameterInfo &&
			FontValue == Other.FontValue &&
			FontPage == Other.FontPage &&
			ExpressionGUID == Other.ExpressionGUID;
	}

	bool operator!=(const FFontParameterValue& Other) const
	{
		return !((*this) == Other);
	}

	typedef const UTexture* ValueType;
	static UE_API ValueType GetValue(const FFontParameterValue& Parameter);

	void GetValue(FMaterialParameterMetadata& OutResult) const
	{
		OutResult.Value = FMaterialParameterValue(FontValue, FontPage);
#if WITH_EDITORONLY_DATA
		OutResult.ExpressionGuid = ExpressionGUID;
#endif
	}
};

/** Editable Toon profile parameter. */
USTRUCT(BlueprintType, ScriptPackage=Engine)
struct FToonProfileParameterValue
{
	GENERATED_USTRUCT_BODY()

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = ToonProfileParameterValue)
	FMaterialParameterInfo ParameterInfo;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = ToonProfileParameterValue)
	TObjectPtr<class UToonProfile> ParameterValue;

	UPROPERTY()
	FGuid ExpressionGUID;

	explicit FToonProfileParameterValue(const FMaterialParameterInfo& InParameterInfo = FMaterialParameterInfo(), class UToonProfile* InValue = nullptr)
		: ParameterInfo(InParameterInfo)
		, ParameterValue(InValue)
	{
	}

	bool IsOverride() const { return true; }

	bool IsValid() const { return GetValue(*this) != nullptr; }

	bool operator==(const FToonProfileParameterValue& Other) const
	{
		return
			ParameterInfo == Other.ParameterInfo &&
			ParameterValue == Other.ParameterValue &&
			ExpressionGUID == Other.ExpressionGUID;
	}

	bool operator!=(const FToonProfileParameterValue& Other) const
	{
		return !((*this) == Other);
	}

	typedef const UToonProfile* ValueType;
	static ValueType GetValue(const FToonProfileParameterValue& Parameter) { return Parameter.ParameterValue; }

	void GetValue(FMaterialParameterMetadata& OutResult) const
	{
		OutResult.Value = ParameterValue;
#if WITH_EDITORONLY_DATA
		OutResult.ExpressionGuid = ExpressionGUID;
#endif
	}
};

USTRUCT(BlueprintType)
struct FUserSceneTextureOverride
{
	GENERATED_USTRUCT_BODY()
		
	/** Key value of NONE represents override of UserSceneTexture output */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category=UserSceneTextureOverrideValue)
	FName Key;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category=UserSceneTextureOverrideValue)
	FName Value;
};

struct FPostProcessBlendableOverrides
{
	bool bOverrideBlendableLocation = false;
	bool bOverrideBlendablePriority = false;
	TEnumAsByte<EBlendableLocation> BlendableLocationOverride = BL_SceneColorAfterTonemapping;
	int32 BlendablePriorityOverride = 0;
};

template<class T>
bool CompareValueArraysByExpressionGUID(const TArray<T>& InA, const TArray<T>& InB)
{
	if (InA.Num() != InB.Num())
	{
		return false;
	}
	if (!InA.Num())
	{
		return true;
	}
	TArray<T> AA(InA);
	TArray<T> BB(InB);
	// Layer and blend parameters of one expression share its GUID, so equal GUIDs are ordered by parameter info to give equal sets one order.
	const auto Less = [](const T& A, const T& B)
	{
		if (A.ExpressionGUID != B.ExpressionGUID)
		{
			return B.ExpressionGUID < A.ExpressionGUID;
		}
		const FMaterialParameterInfo& InfoA = A.ParameterInfo;
		const FMaterialParameterInfo& InfoB = B.ParameterInfo;
		if (InfoA.Name != InfoB.Name)
		{
			return InfoA.Name.LexicalLess(InfoB.Name);
		}
		if (InfoA.Association != InfoB.Association)
		{
			return InfoA.Association < InfoB.Association;
		}
		return InfoA.Index < InfoB.Index;
	};
	AA.Sort(Less);
	BB.Sort(Less);
	return AA == BB;
}

USTRUCT()
struct FMaterialInstanceCachedData
{
	GENERATED_USTRUCT_BODY()

	UE_API static const FMaterialInstanceCachedData EmptyData;

#if WITH_EDITOR
	void InitializeForConstant(const FMaterialLayersFunctions* Layers, const FMaterialLayersFunctions* ParentLayers);
#endif // WITH_EDITOR
	void InitializeForDynamic(const FMaterialLayersFunctions* ParentLayers);

	UPROPERTY()
	TArray<int32> ParentLayerIndexRemap;
};

enum class EMaterialInstanceClearParameterFlag
{
	None = 0u,
	Numeric = (1u << 0),
	Texture = (1u << 1),
	Static = (1u << 2),

	AllNonStatic = Numeric | Texture,
	All = AllNonStatic | Static,
};
ENUM_CLASS_FLAGS(EMaterialInstanceClearParameterFlag);

UCLASS(abstract, BlueprintType, MinimalAPI, Partial)
class UMaterialInstance : public UMaterialInterface
{
	GENERATED_UCLASS_BODY()

#if WITH_EDITORONLY_DATA
	UE_API UMaterialInstanceEditorOnlyData* GetEditorOnlyData();
	UE_API const UMaterialInstanceEditorOnlyData* GetEditorOnlyData() const;
#endif // WITH_EDITORONLY_DATA

	/** Parent material. */
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category=MaterialInstance, AssetRegistrySearchable)
	TObjectPtr<class UMaterialInterface> Parent;

	/** An override material which will be used instead of this one when rendering with Nanite. */
	UPROPERTY(EditAnywhere, Category = MaterialInstance)
	FMaterialOverrideNanite NaniteOverrideMaterial;

	/** Cheaper stand-in to render with when the mesh is small on screen (see r.MaterialLOD.ScreenSize). */
	UPROPERTY(EditAnywhere, Category = LODSettings)
	TObjectPtr<class UMaterialInstance> LODMaterial;
	/** True when this instance IS a stand-in, so a stand-in is never substituted for a stand-in. */
	UPROPERTY(EditAnywhere, Category = LODSettings)
	bool bIsLODMaterial = false;

	/** Final instances only let their descendants change values that do not create static permutations. */
	UPROPERTY(EditAnywhere, Category=Material)
	bool bFinal = false;

	/**
	 * Gets static parameter set for this material.
	 *
	 * @returns Static parameter set.
	 */
	UE_API bool HasStaticParameters() const;
	UE_API FStaticParameterSet GetStaticParameters() const;

	/** Returns the material layer palette this instance declares itself, or null when it declares none. */
	FMaterialLayerPalette const* GetOwnMaterialLayerPalette() const
	{
		return StaticParametersRuntime.MaterialLayerPalette.IsEmpty() ? nullptr : &StaticParametersRuntime.MaterialLayerPalette;
	}

	const FMaterialInstanceCachedData& GetCachedInstanceData() const { return CachedData ? *CachedData : FMaterialInstanceCachedData::EmptyData; }

	/** Defines SpecularProfile override used by this instance. If not set, it uses the parent ones. */
	UPROPERTY()
	TObjectPtr<USpecularProfile> SpecularProfileOverride;

	/**
	 * Indicates whether the instance has static permutation resources (which are required when static parameters are present)
	 * Read directly from the rendering thread, can only be modified with the use of a FMaterialUpdateContext.
	 * When true, StaticPermutationMaterialResources will always be valid and non-null.
	 */
	UPROPERTY()
	uint8 bHasStaticPermutationResource:1;

	/** Defines if SubsurfaceProfile from this instance is used or it uses the parent one. */
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = MaterialInstance)
	uint8 bOverrideSubsurfaceProfile:1;

	/** Defines if SpecularProfile from this instance is used or it uses the parent one. */
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = MaterialInstance)
	uint8 bOverrideSpecularProfile:1;

	/** Defines if ToonProfile from this instance is used or it uses the parent one. */
	UPROPERTY()
	uint8 bOverrideToonProfile_DEPRECATED:1;

	/** For post process materials, use BlendableLocationOverride. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = MaterialInstance)
	uint8 bOverrideBlendableLocation:1;

	/** For post process materials, use BlendablePriorityOverride. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = MaterialInstance)
	uint8 bOverrideBlendablePriority : 1;

	/** Defines if PhysMaterial from this instance is used or if the parent one is used. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = MaterialInstance)
	uint8 bOverridePhysMaterial : 1;

	uint8 TwoSided : 1;
	uint8 bIsThinSurface : 1;
	uint8 DitheredLODTransition : 1;
	uint8 bCastDynamicShadowAsMasked : 1;
	uint8 bOutputTranslucentVelocity : 1;
	uint8 bIsShadingModelFromMaterialExpression : 1;
	uint8 bHasPixelAnimation : 1;
	uint8 bEnableTessellation : 1;
	uint8 bEnableDisplacementFade : 1;
	uint8 bCompatibleWithLumenCardSharing : 1;
protected:
	uint8 bLoadedCachedData : 1;

public:
	TEnumAsByte<EBlendMode> BlendMode;

	TEnumAsByte<ETranslucencyLightingMode> TranslucencyLightingMode;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = MaterialInstance)
	TEnumAsByte<EBlendableLocation> BlendableLocationOverride;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = MaterialInstance)
	int32 BlendablePriorityOverride;

	FMaterialShadingModelField ShadingModels;

private:
	/** This instance resource has been created and is still alive (the render thread hasn't destroyed it yet). Set under RenderProxyMutex; the render-thread clear and the FinishDestroy poll are a one-way handshake. */
	mutable bool bResourceCreated = false;
	/** This instance is caching uniform expressions (the render thread hasn't canceled its creation). */
	mutable bool bCachingUniformExpressions = false;
	/** Game thread. Set once IsReadyForFinishDestroy queued the render command that clears RenderThreadRenderProxy and bResourceCreated. */
	bool bRenderThreadRenderProxyReleaseQueued = false;

public:
	//Cached copies of the base property overrides or the value from the parent to avoid traversing the parent chain for each access.
	float OpacityMaskClipValue;

	FDisplacementScaling DisplacementScaling;
	FDisplacementFadeRange DisplacementFadeRange;

	float MaxWorldPositionOffsetDisplacement;

protected:
	uint32 UsageFlags = 0;

public:
	inline bool GetReentrantFlag(bool bIsInGameThread = IsInGameThread()) const
	{
#if WITH_EDITOR
		if (!IsInParallelGameThread())
		{
			return GetReentrantFlagForCurrentThread();
		}
#endif
		return false;
	}

	inline void SetReentrantFlag(const bool bValue, bool bIsInGameThread = IsInGameThread())
	{
#if WITH_EDITOR
		if (!IsInParallelGameThread())
		{
			SetReentrantFlagForCurrentThread(bValue);
		}
#endif
	}

private:
#if WITH_EDITOR
	/** Reentrance (a cycle in the parent chain) is tracked per thread, so concurrent evaluation of a shared parent is not reentrant. */
	UE_API bool GetReentrantFlagForCurrentThread() const;
	UE_API void SetReentrantFlagForCurrentThread(bool bValue);
#endif

public:

	/** Scalar parameters. */
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category=MaterialInstance, meta = (EditFixedOrder, TitleProperty = "Name"))
	TArray<struct FScalarParameterValue> ScalarParameterValues;

	/** Vector parameters. */
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category=MaterialInstance, meta = (EditFixedOrder, TitleProperty = "Name"))
	TArray<struct FVectorParameterValue> VectorParameterValues;

	/** DoubleVector parameters. */
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = MaterialInstance, meta = (EditFixedOrder, TitleProperty = "Name"))
	TArray<struct FDoubleVectorParameterValue> DoubleVectorParameterValues;

	/** Texture parameters. */
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category=MaterialInstance, meta = (EditFixedOrder, TitleProperty = "Name"))
	TArray<struct FTextureParameterValue> TextureParameterValues;

	/** Texture Collection parameters. */
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = MaterialInstance, meta = (EditFixedOrder, TitleProperty = "Name"))
	TArray<struct FTextureCollectionParameterValue> TextureCollectionParameterValues;

	/** Parameter Collection parameters. */
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = MaterialInstance, meta = (EditFixedOrder, TitleProperty = "Name"))
	TArray<struct FParameterCollectionParameterValue> ParameterCollectionParameterValues;

	/** RuntimeVirtualTexture parameters. */
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = MaterialInstance, meta = (EditFixedOrder, TitleProperty = "Name"))
	TArray<struct FRuntimeVirtualTextureParameterValue> RuntimeVirtualTextureParameterValues;

	/** Sparse Volume Texture parameters. */
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = MaterialInstance, meta = (EditFixedOrder, TitleProperty = "Name"))
	TArray<struct FSparseVolumeTextureParameterValue> SparseVolumeTextureParameterValues;

	/** Font parameters. */
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = MaterialInstance, meta = (EditFixedOrder, TitleProperty = "Name"))
	TArray<struct FFontParameterValue> FontParameterValues;

	/** Toon Profile parameters. */
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = MaterialInstance, meta = (EditFixedOrder, TitleProperty = "Name"))
	TArray<struct FToonProfileParameterValue> ToonProfileParameterValues;

	/** Material cache field parameters. Assigned by the system that owns the geometry, not authored. */
	UPROPERTY(meta = (EditFixedOrder))
	TArray<struct FMaterialCacheFieldParameterValue> MaterialCacheFieldParameterValues;

	/** User scene texture overrides.  Applies to post process domain materials only. */
	UPROPERTY(EditAnywhere, Category = MaterialInstance)
	TArray<struct FUserSceneTextureOverride> UserSceneTextureOverrides;

	UPROPERTY(EditAnywhere, Category=MaterialInstance)
	struct FMaterialInstanceBasePropertyOverrides BasePropertyOverrides;

#if WITH_EDITOR
	/** Whether static parameter permutations should be disabled (e.g. due to having a restricted parent material) */
	bool bDisallowStaticParameterPermutations;

	/**
	 * Set on transient instances that only exist to force static mesh usage for editor previews and thumbnails. It is the one
	 * instance that keeps its overrides, and so its own permutation, below a final ancestor, see EnforceFinal. Never saved.
	 */
	bool bIsStaticMeshUsagePreview = false;
#endif

	UE_DEPRECATED(5.8, "Exposed public Instance Render Proxy derivative has been moved to protected. Please use either GetRenderProxy or GetInstanceRenderProxy.")
	class FMaterialInstanceRenderProxy* Resource;

#if WITH_EDITOR
	UE_API virtual void OnCookEvent(UE::Cook::ECookEvent CookEvent, UE::Cook::FCookEventContext& CookContext) override;
#endif
	UE_API virtual float GetTextureDensity(FName TextureName, const struct FMeshUVChannelInfo& UVChannelData) const override;
	UE_API virtual bool CalculateTexturesSamplingInfo(UTexture* Texture, FTextureSamplingInfo& OutTextureSamplingInfo) const override;


	UE_API bool Equivalent(const UMaterialInstance* CompareTo) const;

	// Returns true if using this material instance would be equivalent to using its parent (no overrides of any kind set).
	UE_API virtual bool IsRedundant() const;

	/** True when any parameter array holds an override; shared by IsRedundant and IsRenderRedundant so the array list lives in one place. */
	UE_API bool HasAnyParameterOverride() const;

	/** IsRedundant without the physical-material comparisons, which never reach the renderer; the elision gates use this so a MID differing only in physical material still elides. */
	UE_API bool IsRenderRedundant() const;

	/** True when no non-parameter override source (base properties, Nanite override, static params, physical materials, subsurface/specular/toon profiles) differs from the parent. */
	UE_API bool AreNonParameterOverridesRedundant() const;

	/** AreNonParameterOverridesRedundant without the physical-material checks, which never reach the renderer; the per-set elision gate uses this. */
	UE_API bool AreRenderRelevantNonParameterOverridesRedundant() const;

private:

	/** Static parameter values that are overridden in this instance. */
	UPROPERTY()
	FStaticParameterSetRuntimeData StaticParametersRuntime;

#if WITH_EDITORONLY_DATA
	/**
	 * Parent as it was before a property-system edit of Parent (details panel, set_editor_property), captured in PreEditChange.
	 * Such an edit writes Parent directly, so PostEditChangeProperty restores this and applies the new parent through SetParentInternal.
	 */
	TOptional<TObjectPtr<UMaterialInterface>> ParentBeforeEdit;

	/** Static state captured in PreEditUndo, so PostEditUndo can tell whether the transaction changed it. */
	struct FStaticStateBeforeUndo
	{
		FStaticParameterSet StaticParameters;
		FMaterialInstanceBasePropertyOverrides BasePropertyOverrides;
	};
	TOptional<FStaticStateBeforeUndo> StaticStateBeforeUndo;
#endif // WITH_EDITORONLY_DATA

protected:
	/** Represents this instance to the renderer; for MIDs null until the first non-redundant parameter set. Guarded by RenderProxyMutex; per-frame render-side fetches use RenderThreadRenderProxy. */
	class FMaterialInstanceRenderProxy* RenderProxy = nullptr;

	/**
	 * Render-thread-owned copy of RenderProxy, set by InitResources' last render command and cleared by the one IsReadyForFinishDestroy queues; untracked
	 * render-side fetches (and the Slate loading thread) read it lock-free. Between BeginDestroy's release and that clear, untracked fetches skip it while
	 * instance proxies still resolve their parent chain through it (see ResolveRenderProxy).
	 */
	class FMaterialInstanceRenderProxy* RenderThreadRenderProxy = nullptr;

	/** Guards RenderProxy, the bResourceCreated set and the fallback flags. Transactionally safe: Verse drives MIDs from closed AutoRTFM transactions, where atomics and plain locks are hazards. */
	mutable UE::FTransactionallySafeMutex RenderProxyMutex;

	/** Set, never cleared, when GetRenderProxy() handed out a fallback proxy to a tracked bake; gates the component-side dependent bookkeeping. */
	mutable bool bProvidedFallbackRenderProxy = false;

	/** Set, never cleared, when a static-mesh bake registered this instance on a scene; gates the scene-side bookkeeping. Raised before the bake's proxy re-read and read after publication, both under RenderProxyMutex. */
	mutable bool bRegisteredSceneFallbackDependency = false;

	/** Re-arms the parameter-array re-verification after serialization or reparenting. Game-thread owned: an off-thread reparent materializes the instance (or leaves it parentless), after which the gate never reads it. */
	bool bPendingFullRedundancyCheck = true;

	TUniquePtr<FMaterialInstanceCachedData> CachedData;

	/** Materializes a still proxy-less instance whose overrides were just bulk-copied, runs InitResources once with the proxy in place and refreshes the fallback dependents. */
	UE_API void InitResourcesAfterOverrideCopy();

private:
	/**
	 * GetRenderProxy() body. Render-side resolution skips a proxy BeginDestroy released, unless bIncludeReleasedRenderThreadProxies: instance proxies set it
	 * to resolve their parent chain until FinishDestroy, so a child that garbage collection has not destroyed yet keeps the material its uniform buffer
	 * layout was built for.
	 */
	FMaterialRenderProxy* ResolveRenderProxy(bool bIncludeReleasedRenderThreadProxies) const;

	/** Inline material resources serialized from disk. To be processed on game thread in PostLoad. */
	TArray<FMaterialResource> LoadedMaterialResources;

	/** 
	 * Material resources used for rendering this material instance, in the case of static parameters being present.
	 * These will always be valid and non-null when bHasStaticPermutationResource is true,
	 * But only the entries affected by CacheResourceShadersForRendering will be valid for rendering.
	 * There need to be as many entries in this array as can be used simultaneously for rendering.  
	 * For example the material instance needs to support being rendered at different quality levels and feature levels within the same process.
	 */
	TArray<FMaterialResource*> StaticPermutationMaterialResources;

#if WITH_EDITOR
	struct FTextureParameterOverride
	{
		FTextureParameterOverride(UTexture* InPreviousTexture, UTexture* InOverrideTexture)
			: PreviousTexture(InPreviousTexture)
			, OverrideTexture(InOverrideTexture)
		{}

		TObjectPtr<UTexture> PreviousTexture;
		TObjectPtr<UTexture> OverrideTexture;
	};

	TArray<FTextureParameterOverride> TransientTextureParameterOverrides;

	// Helper for setting an override texture
	void OverrideTextureParameterValue(const UTexture* InTextureToOverride, UTexture* OverrideTexture);
	TObjectPtr<UTexture> OverrideTextureParameterValueInternal(const UTexture* InTextureToOverride, UTexture* OverrideTexture);
	void ResetAllTextureParameterOverrides();
#endif // WITH_EDITOR
public:
	virtual UE_API ~UMaterialInstance();

	// Begin UMaterialInterface interface.
	virtual UE_API UMaterial* GetMaterial() override;
	virtual UE_API const UMaterial* GetMaterial() const override;
	virtual UE_API const UMaterial* GetMaterial_Concurrent(TMicRecursionGuard RecursionGuard = TMicRecursionGuard()) const override;
	virtual UE_API void GetMaterialInheritanceChain(FMaterialInheritanceChain& OutChain) const override;
	virtual UE_API const FMaterialCachedExpressionData& GetCachedExpressionData(TMicRecursionGuard RecursionGuard = TMicRecursionGuard()) const override;
	virtual UE_API FMaterialResource* AllocatePermutationResource();
	virtual UE_API FMaterialResource* GetMaterialResource(EShaderPlatform InShaderPlatform, EMaterialQualityLevel::Type QualityLevel = EMaterialQualityLevel::Num) override;
	virtual UE_API const FMaterialResource* GetMaterialResource(EShaderPlatform InShaderPlatform, EMaterialQualityLevel::Type QualityLevel = EMaterialQualityLevel::Num) const override;

	UE_API bool GetParameterOverrideValue(EMaterialParameterType Type, const FMemoryImageMaterialParameterInfo& ParameterInfo, FMaterialParameterMetadata& OutValue) const;
	virtual UE_API bool GetParameterValue(EMaterialParameterType Type, const FMemoryImageMaterialParameterInfo& ParameterInfo, FMaterialParameterMetadata& OutValue, EMaterialGetParameterValueFlags Flags = EMaterialGetParameterValueFlags::Default) const override;

	virtual UE_API void GetUsedTextures(TArray<UTexture*>& OutTextures, TOptional<EMaterialQualityLevel::Type> InSpecificQualityLevel = TOptional<EMaterialQualityLevel::Type>(), TOptional<EShaderPlatform> InSpecificShaderPlatform = TOptional<EShaderPlatform>()) const override;
	virtual UE_API void GetUsedTexturesAndIndices(TArray<UTexture*>& OutTextures, TArray< TArray<int32> >& OutIndices, EMaterialQualityLevel::Type QualityLevel, EShaderPlatform InShaderPlatform) const override;
	virtual UE_API bool GetTextureParameterValue(const FHashedMaterialParameterInfo& ParameterInfo, class UTexture*& OutValue, bool bOveriddenOnly = false) const override;
	virtual UE_API void OverrideTexture(const UTexture* InTextureToOverride, UTexture* OverrideTexture, ERHIFeatureLevel::Type InFeatureLevel) override;
	virtual UE_API void SetNumericParameterDefault(EMaterialParameterType Type, const FHashedMaterialParameterInfo& ParameterInfo, const UE::Shader::FValue& Value,EShaderPlatform InShaderPlatform) override;
	virtual UE_API void ClearNumericParameterDefault(EMaterialParameterType Type, const FHashedMaterialParameterInfo& ParameterInfo, EShaderPlatform InShaderPlatform) override;
	virtual UE_API uint32 GetUsageFlags() const override;
	virtual UE_API bool GetUsageByFlag(const EMaterialUsage Usage) const override;
	virtual UE_API bool SetMaterialUsage(EMaterialUsage Usage) override;
	virtual UE_API bool GetMaterialLayers(FMaterialLayersFunctions& OutLayers, TMicRecursionGuard RecursionGuard = TMicRecursionGuard()) const override;
	virtual UE_API bool IsDependent(UMaterialInterface* TestDependency) override;
	virtual UE_API bool IsDependent_Concurrent(UMaterialInterface* TestDependency, TMicRecursionGuard RecursionGuard) override;
	virtual UE_API void GetDependencies(TSet<UMaterialInterface*>& Dependencies) override;

	/** Controls how InitializeRenderProxy wires up the freshly-created render proxy. */
	enum class ERenderProxyInitMode : uint8
	{
		Deferred,	// Allocate and wire the parent; parameters and cached data are pushed by a later InitResources on the game thread.
		Immediate,	// Additionally run InitResources and the dependent flush now - lazy creation from a parameter change has no later InitResources.
	};

	/** Lazily creates the FMaterialInstanceRenderProxy for this instance; returns true when this call published it (false if it already existed, another thread won, or this instance can never render). */
	UE_API bool InitializeRenderProxy(ERenderProxyInitMode InitMode = ERenderProxyInitMode::Deferred);

	/** Game thread. Dirties/rebuilds everything registered against this instance's fallback proxy (called on materialization or a proxy-less reparent). */
	UE_API void FlushFallbackProxyDependents();

	/** Game thread. Completes an off-thread Immediate materialization: InitResources plus the dependent flush. */
	UE_API void FinishDeferredRenderProxyInitialization();
	virtual UE_API FMaterialRenderProxy* GetRenderProxy() const override;
	/** May be null (lazy creation): null-check, or use GetRenderProxy() for a never-null fallback. A non-null proxy has its parent wired; parameters follow with InitResources. Locks RenderProxyMutex (held to commit inside a transaction). */
	inline FMaterialInstanceRenderProxy* GetInstanceRenderProxy() const
	{
		UE::TUniqueLock Lock(RenderProxyMutex);
		return RenderProxy;
	}

	/** Render thread only. Non-blocking read for code already holding a lock a committing transaction needs (the scene dependents lock); false means contended, and callers must then assume the proxy exists. */
	inline bool TryGetInstanceRenderProxy(FMaterialInstanceRenderProxy*& OutRenderProxy) const
	{
		OutRenderProxy = nullptr;
		if (!RenderProxyMutex.TryLock())
		{
			return false;
		}
		OutRenderProxy = RenderProxy;
		RenderProxyMutex.Unlock();
		return true;
	}

	/** Conservative elision test on the parameter arrays: true only when every override is a compared global type (scalar/vector/texture/font) value-equal to the parent's; anything else vetoes. */
	UE_API bool AreParameterOverridesValueRedundant() const;

	/** Elision fast path: re-verifies the non-parameter overrides on every set and the parameter arrays only while bPendingFullRedundancyCheck is set. */
	bool AreRemainingOverridesValueRedundant();

	/** True when this instance can elide creating its render proxy on a redundant parameter set (immutable non-MID parent, game thread, runtime only). */
	UE_API bool IsEligibleForRenderProxyElision() const;

	/**
	 * Shared render-proxy preparation for parameter setters (including Engine-typed setters outside RenderAssets):
	 * invalidates path-traced output, applies elision when bSingleOverrideRedundant is true and eligible, lazily creates
	 * the proxy if needed, and returns the proxy to push the single-parameter render command to (or nullptr if no push is needed).
	 */
	UE_API FMaterialInstanceRenderProxy* PrepareRenderProxyForParameterUpdate(bool bSingleOverrideRedundant);

	virtual UE_API UMaterialInterface* GetNaniteOverride(TMicRecursionGuard RecursionGuard = TMicRecursionGuard()) const override;
	virtual UE_API USubsurfaceProfile* GetSubsurfaceProfile_Internal() const override;
	virtual UE_API uint32 NumSubsurfaceProfileRoot_Internal() const override;
	virtual UE_API USubsurfaceProfile* GetSubsurfaceProfileRoot_Internal(uint32 Index) const override;
	virtual UE_API USubsurfaceProfile* GetSubsurfaceProfileOverride_Internal() const override;
	virtual UE_API uint32 NumSpecularProfile_Internal() const override;
	virtual UE_API USpecularProfile* GetSpecularProfile_Internal(uint32 Index) const override;
	virtual UE_API USpecularProfile* GetSpecularProfileOverride_Internal() const override;
	virtual UE_API bool UpdateLightmassTextureTracking() override;
	virtual UE_API bool GetCastShadowAsMasked() const override;
	virtual UE_API float GetEmissiveBoost() const override;
	virtual UE_API float GetDiffuseBoost() const override;
	virtual UE_API float GetExportResolutionScale() const override;
#if WITH_EDITOR
	virtual UE_API bool GetTexturesInPropertyChain(EMaterialProperty InProperty, TArray<UTexture*>& OutTextures,
		TArray<FName>* OutTextureParamNames, struct FStaticParameterSet* InStaticParameterSet,
		ERHIFeatureLevel::Type InFeatureLevel, EMaterialQualityLevel::Type InQuality) override;
#endif
	virtual UE_API void RecacheUniformExpressions(bool bRecreateUniformBuffer) const override;
	virtual UE_API bool GetRefractionSettings(float& OutBiasValue) const override;
	virtual UE_API bool GetUserSceneTextureOverride(FName& InOutName) const override;
	virtual UE_API EBlendableLocation GetBlendableLocation(const UMaterial* Base) const override;
	virtual UE_API int32 GetBlendablePriority(const UMaterial* Base) const override;

	virtual UE_API FGraphEventArray PrecachePSOs(const FPSOPrecacheVertexFactoryDataList& VertexFactoryDataList, const FPSOPrecacheParams& PreCacheParams, EPSOPrecachePriority Priority, TArray<FMaterialPSOPrecacheRequestID>& OutMaterialPSORequestIDs) override;


#if WITH_EDITOR
	UE_API virtual void ForceRecompileForRendering(EMaterialShaderPrecompileMode CompileMode = EMaterialShaderPrecompileMode::Default) override;
#endif // WITH_EDITOR

	UE_API virtual float GetOpacityMaskClipValue() const override;
	UE_API virtual bool GetCastDynamicShadowAsMasked() const override;
	UE_API virtual EBlendMode GetBlendMode() const override;
	UE_API virtual FMaterialShadingModelField GetShadingModels() const override;
	UE_API virtual ETranslucencyLightingMode GetTranslucencyLightingMode() const override;
	UE_API virtual bool IsShadingModelFromMaterialExpression() const override;
	UE_API virtual bool IsTwoSided() const override;
	UE_API virtual bool IsThinSurface() const override;
	UE_API virtual bool IsTranslucencyWritingVelocity() const override;
	UE_API virtual bool IsTranslucencyVelocityFromDepth() const override;
	UE_API virtual bool IsDitheredLODTransition() const override;
	UE_API virtual bool IsMasked() const override;
	UE_API virtual bool WritesToRuntimeVirtualTexture() const override;
	UE_API virtual bool HasMeshPaintTexture() const override;
	UE_API virtual bool HasCustomPrimitiveData() const override;
	UE_API virtual FDisplacementScaling GetDisplacementScaling() const override;
	UE_API virtual bool IsDisplacementFadeEnabled() const override;
	UE_API virtual FDisplacementFadeRange GetDisplacementFadeRange() const override;
	UE_API virtual float GetMaxWorldPositionOffsetDisplacement() const override;
	UE_API virtual bool ShouldAlwaysEvaluateWorldPositionOffset() const override;
	UE_API virtual bool IsDeferredDecal() const override;
	UE_API virtual bool IsUIMaterial() const override;
	UE_API virtual bool IsPostProcessMaterial() const override;
	UE_API virtual bool IsLightFunctionMaterial() const override;
	UE_API virtual bool HasVertexInterpolator() const override;
	UE_API virtual bool HasCustomizedUVs() const override;
	UE_API virtual bool HasPixelAnimation() const override;

	UE_API virtual bool CastsRayTracedShadows() const override;
	UE_API virtual bool IsTessellationEnabled() const override;
	UE_API virtual bool HasSubstrateRoughnessTracking() const override;
	UE_API virtual bool IsCompatibleWithLumenCardSharing() const override;

	/** Checks to see if an input property should be active, based on the state of the material */
	UE_API virtual bool IsPropertyActive(EMaterialProperty InProperty) const override;
#if WITH_EDITOR
	/* returns whether valid compilation output exists. Outputs all default textures used by the material, based on the compilation output. */
	UE_API virtual bool TryGetUsedTexturesInCookCache(TArray<TObjectPtr<UObject>>& OutTextures) override;

#endif // WITH_EDITOR
	//~ End UMaterialInterface Interface.

	//~ Begin UObject Interface.
	virtual UE_API void GetResourceSizeEx(FResourceSizeEx& CumulativeResourceSize) override;
	virtual UE_API void PostInitProperties() override;	
#if WITH_EDITOR
	virtual UE_API void BeginCacheForCookedPlatformData(const ITargetPlatform *TargetPlatform) override;
	virtual UE_API bool IsCachedCookedPlatformDataLoaded(const ITargetPlatform* TargetPlatform) override;
	virtual UE_API void ClearCachedCookedPlatformData(const ITargetPlatform *TargetPlatform) override;
	virtual UE_API void ClearAllCachedCookedPlatformData() override;

	virtual UE_API void AppendCompileStateDebugInfo(FStringBuilderBase& OutDebugInfo) const override;
#endif
	virtual UE_API void PreSave(FObjectPreSaveContext ObjectSaveContext) override;
	virtual UE_API void Serialize(FArchive& Ar) override;
	virtual UE_API void PostDuplicate(bool bDuplicateForPIE) override;
	virtual UE_API void PostLoad() override;
#if WITH_EDITORONLY_DATA
	UE_API static void DeclareConstructClasses(TArray<FTopLevelAssetPath>& OutConstructClasses, const UClass* SpecificSubclass);
#endif
	virtual UE_API void BeginDestroy() override;
	virtual UE_API bool IsReadyForFinishDestroy() override;
	virtual UE_API void FinishDestroy() override;
	UE_API static void AddReferencedObjects(UObject* InThis, FReferenceCollector& Collector);
#if WITH_EDITOR
	virtual UE_API void PreEditChange(FProperty* PropertyAboutToChange) override;
	virtual UE_API void PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent) override;
	virtual UE_API void PreEditUndo() override;
	virtual UE_API void PostEditUndo() override;
	virtual UE_API bool Modify(bool bAlwaysMarkDirty = true) override;
	virtual UE_API void PostTransacted(const FTransactionObjectEvent& TransactionEvent) override;
	virtual UE_API bool CanEditChange(const FProperty* InProperty) const override;
	virtual UE_API void GetAssetRegistryTags(FAssetRegistryTagsContext Context) const override;
	virtual UE_API EDataValidationResult IsDataValid(class FDataValidationContext& Context) const override;

	/**
	 * Sets new static parameter overrides on the instance and recompiles the static permutation resources if needed (can be forced with bForceRecompile).
	 * Can be passed either a minimal parameter set (overridden parameters only) or the entire set generated by GetStaticParameterValues().
	 * Can also trigger recompile based on new set of FMaterialInstanceBasePropertyOverrides 
	 */
	UE_API void UpdateStaticPermutation(const FStaticParameterSet& NewParameters, FMaterialInstanceBasePropertyOverrides& NewBasePropertyOverrides, const bool bForceStaticPermutationUpdate = false, FMaterialUpdateContext* MaterialUpdateContext = nullptr);
	/** Updates all default textures of this material instance, based on permutations and Parent Material. */
	UE_API void UpdateReferencedDefaultTextures();

	/**
	* Set just the permutation parameters, without triggering any shader compilation.
	* This is useful for operations which require the Material Instance to have the right data
	* but it will be invalid for rendering until UpdateStaticPermutation() is called.
	*/
	UE_API void SetPermutationParameters(const FStaticParameterSet& InParameters, FMaterialInstanceBasePropertyOverrides& InBasePropertyOverrides);

	/**
	* Sets new static parameter overrides on the instance and recompiles the static permutation resources if needed.
	* Can be passed either a minimal parameter set (overridden parameters only) or the entire set generated by GetStaticParameterValues().
	*/
	UE_API void UpdateStaticPermutation(const FStaticParameterSet& NewParameters, FMaterialUpdateContext* MaterialUpdateContext = nullptr);
	/** Ensure's static permutations for current parameters and overrides are upto date. */
	UE_API void UpdateStaticPermutation(FMaterialUpdateContext* MaterialUpdateContext = nullptr);

	UE_API void SwapLayerParameterIndices(int32 OriginalIndex, int32 NewIndex);
	UE_API void RemoveLayerParameterIndex(int32 Index);

	/** Moves layer and blend parameter values to new layer indices. InRemapLayerIndices maps each old layer index to its new one, INDEX_NONE drops the values. */
	UE_API void RemapLayerParameterIndices(TArray<int32> const& InRemapLayerIndices);
	
	/**
	 * Updates bDisallowStaticParameterPermutations for the current parent.
	 */
	UE_API void ValidateStaticPermutationAllowed();

	/**
	 * Returns true if this instance stores static parameter, material layer or permuting base property overrides. Below a final
	 * ancestor it stores none once EnforceFinal has run, see HasStashedStaticPermutationOverrides for the ones stashed.
	 */
	UE_API bool HasStaticPermutationOverrides() const;

	/**
	 * Keeps the rule that an instance below a final ancestor stores no override that needs a static permutation, so every reader
	 * of its static parameters, layer stack and base property overrides sees what it renders with. Overrides that break the rule
	 * are moved to FinalStash, or dropped if overrides are already stashed there.
	 * Returns true if anything changed.
	 */
	UE_API bool EnforceFinal();

	/** Returns true if overrides of this instance are stashed for a final ancestor, see EnforceFinal. */
	UE_API bool HasStashedStaticPermutationOverrides() const;

	/**
	 * Returns false for instances of landscape materials. Landscape builds its layer combinations as child instances with
	 * their own permutations, which a final ancestor would suppress.
	 */
	UE_API bool CanBeFinal() const;
#endif // WITH_EDITOR

	//~ End UObject Interface.

	/**
	 * Recompiles static permutations if necessary.
	 * Note: This modifies material variables used for rendering and is assumed to be called within a FMaterialUpdateContext!
	 */
	UE_API void InitStaticPermutation(EMaterialShaderPrecompileMode PrecompileMode = EMaterialShaderPrecompileMode::Default);

	UE_API void UpdateOverridableBaseProperties();

	/** Returns this instance if it is final, else its nearest final material instance ancestor, else null. */
	UE_API UMaterialInstance const* FindFinalInstance() const;

	/** Returns true if this instance or any material instance in its parent chain is final. */
	UE_API bool IsFinalOrHasFinalAncestor() const;

	/** Returns the nearest final material instance strictly above this instance, the one that forbids it new shader permutations, else null. */
	UE_API UMaterialInstance const* FindFinalAncestor() const;

	/**
	 * Returns the instance whose static parameters, material layers and permuting base property overrides apply to this one,
	 * its outermost final ancestor when suppressed, else itself. Values not overridden there resolve from its parents as usual.
	 * Usage flags set automatically in the editor go to it.
	 */
	UE_API UMaterialInstance const* GetStaticParameterSource() const;

#if WITH_EDITOR
	/** 
	 * Cache resource shaders for rendering on the given shader platform. 
	 * If a matching shader map is not found in memory or the DDC, a new one will be compiled.
	 * The results will be applied to this FMaterial in the renderer when they are finished compiling.
	 * Note: This modifies material variables used for rendering and is assumed to be called within a FMaterialUpdateContext!
	 */
	UE_API void CacheResourceShadersForCooking(
		EShaderPlatform ShaderPlatform,
		TArray<FMaterialResourceForCooking>& OutCachedMaterialResources,
		EMaterialShaderPrecompileMode PrecompileMode = EMaterialShaderPrecompileMode::Default,
		const ITargetPlatform* TargetPlatform = nullptr,
		bool bBlocking = false
	);
#endif

	/** 
	 * Gathers actively used shader maps from all material resources used by this material instance
	 * Note - not refcounting the shader maps so the references must not be used after material resources are modified (compilation, loading, etc)
	 */
	UE_API void GetAllShaderMaps(TArray<FMaterialShaderMap*>& OutShaderMaps);

	UE_API virtual void GetAllParametersOfType(EMaterialParameterType Type, TMap<FMaterialParameterInfo, FMaterialParameterMetadata>& OutParameters) const override;
#if WITH_EDITORONLY_DATA
	UE_API virtual bool IterateDependentFunctions(TFunctionRef<bool(UMaterialFunctionInterface*)> Predicate) const override;
	UE_API virtual void GetDependentFunctions(TArray<class UMaterialFunctionInterface*>& DependentFunctions) const override;
#endif // WITH_EDITORONLY_DATA

#if WITH_EDITOR
	/** Add to the set any texture referenced by expressions, including nested functions, as well as any overrides from parameters. */
	UE_API virtual void GetReferencedTexturesAndOverrides(TSet<const UTexture*>& InOutTextures) const override;

	UE_API virtual void UpdateCachedData();
#endif

	UE_DEPRECATED(5.8, "Use parameterless version returning a uint64; SHA1 hashes are no longer used")
	inline void GetBasePropertyOverridesHash(FSHAHash& OutHash) const
	{
		uint64 NewHash = GetBasePropertyOverridesHash();
		OutHash = FSHA1::HashBuffer(&NewHash, sizeof(NewHash));
	}
	UE_API uint64 GetBasePropertyOverridesHash() const;
	UE_API virtual bool HasOverridenBaseProperties() const;

#if WITH_EDITOR
	UE_API FString GetBasePropertyOverrideString() const;
#endif

	/**
	 * Determine whether this Material Instance is a child of another Material
	 *
	 * @param	Material	Material to check against
	 * @return	true if this Material Instance is a child of the other Material.
	 */
	UE_API bool IsChildOf(const UMaterialInterface* Material) const;


#if !(UE_BUILD_SHIPPING || UE_BUILD_TEST)
	/**
	 * Output to the log which materials and textures are used by this material.
	 * @param Indent	Number of tabs to put before the log.
	 */
	UE_API virtual void LogMaterialsAndTextures(FOutputDevice& Ar, int32 Indent) const override;
#endif
	UE_DEPRECATED(5.7, "Please use GetMaterialResource with EShaderPlatform argument and not ERHIFeatureLevel::Type")
	UE_API void ValidateTextureOverrides(ERHIFeatureLevel::Type InFeatureLevel) const;
	UE_API void ValidateTextureOverrides(EShaderPlatform InShaderPlatform) const;

	/**
	 *	Returns all the Guids related to this material. For material instances, this includes the parent hierarchy.
	 *  Used for versioning as parent changes don't update the child instance Guids.
	 *
	 *	@param	bIncludeTextures	Whether to include the referenced texture Guids.
	 *	@param	OutGuids			The list of all resource guids affecting the precomputed lighting system and texture streamer.
	 */
	UE_API virtual void GetLightingGuidChain(bool bIncludeTextures, TArray<FGuid>& OutGuids) const override;

	/**
	 * Looks through this Instance and all its parents for the relevant texture.
	 * At editor time, it looks through all default textures. 
	 * At runtime, it has access to default textures based on cook output, if ShouldStripUnusedDefaultTextures returns true.
	 * @return The default texture that is relevant to the given Idx or nullptr if not present.
	 */
	UE_API virtual TObjectPtr<UObject> GetDefaultTextureAtIdx(const int32 InIdx, TMicRecursionGuard RecursionGuard = TMicRecursionGuard()) override;

	UE_API virtual void DumpDebugInfo(FOutputDevice& OutputDevice) const override;
	void SaveShaderStableKeys(const class ITargetPlatform* TP);
	UE_API virtual void SaveShaderStableKeysInner(const class ITargetPlatform* TP, const struct FStableShaderKeyAndValue& SaveKeyVal) override;

#if WITH_EDITOR
	UE_API virtual void GetShaderTypes(EShaderPlatform Platform, const ITargetPlatform* TargetPlatform, TArray<FDebugShaderTypeInfo>& OutShaderInfo) override;
#endif // WITH_EDITOR

#if WITH_EDITOR
	UE_API void BeginAllowCachingStaticParameterValues();
	UE_API void EndAllowCachingStaticParameterValues();
#endif // WITH_EDITOR

	UE_API virtual void CacheShaders(EMaterialShaderPrecompileMode CompileMode) override;
#if WITH_RUNTIME_FEATURE_LEVEL_SWITCH
	UE_API virtual int64 ReleaseRuntimeFeatureLevelSwitchShaderCode(EShaderPlatform InactivePlatform) override;
	UE_API virtual void PreloadRuntimeFeatureLevelSwitchShaderCode(EShaderPlatform TargetPlatform, FGraphEventArray& OutCompletionEvents) override;
#endif
#if WITH_EDITOR
	UE_API virtual void CacheGivenTypesForCooking(EShaderPlatform Platform, ERHIFeatureLevel::Type InFeatureLevel, EMaterialQualityLevel::Type QualityLevel, const TArray<const FVertexFactoryType*>& VFTypes, const TArray<const FShaderPipelineType*> PipelineTypes, const TArray<const FShaderType*>& ShaderTypes) override;
#endif
	UE_API virtual bool IsComplete() const override;

#if WITH_EDITOR
	UE_API virtual bool IsCompiling() const override;
#endif

	/** Tracking of in-flight uniform expression cache update operations for the material instance, for thread safety destroying the resource. */
	void StartCacheUniformExpressions() const;
	void FinishCacheUniformExpressions() const;

	UE_API virtual void UpdateShaderMapDerivedData() override;

protected:
	/**
	* Copies the uniform parameters (scalar, vector and texture) from a material or instance hierarchy.
	* This will typically be faster than parsing all expressions but still slow as it must walk the full
	* material hierarchy as each parameter may be overridden at any level in the chain.
	* Note: This will not copy static or font parameters
	*/
	UE_API void CopyMaterialUniformParametersInternal(UMaterialInterface* Source);

	/**
	 * Updates parameter names on the material instance, returns true if parameters have changed.
	 */
	UE_API bool UpdateParameters();

	/** Directly set the usage flags. Should only be called from within SetMaterialUsage(). */
	UE_API void SetUsageByFlag(EMaterialUsage Usage, bool NewValue);

	UE_API bool SetParentInternal(class UMaterialInterface* NewParent, bool RecacheShaders);

	/** Returns the textures which are used by the Uniform Expressions of the given Material Resource, along with any existing transient overrides. */
	UE_API virtual void GetTextureExpressionValues(const FMaterialResource* MaterialResource, TArray<UTexture*>& OutTextures, TArray<TArray<int32>>* OutIndices = nullptr, bool bIncludeTextureCollections = false, bool bAllowOverrides = false) const override;
	void GetTextureCollectionExpressionValues(const FMaterialResource* MaterialResource, TArray<UTextureCollection*>& OutTextureCollections) const;

	/**
	 * Internal interface for setting / updating values for material instances.
	 */
	UE_API void ReserveParameterValuesInternal(EMaterialParameterType Type, int32 Capacity);
	UE_API void AddParameterValueInternal(const FMaterialParameterInfo& ParameterInfo, const FMaterialParameterMetadata& Meta, EMaterialSetParameterValueFlags Flags = EMaterialSetParameterValueFlags::None);
	UE_API void SetParameterValueInternal(const FMaterialParameterInfo& ParameterInfo, const FMaterialParameterMetadata& Meta, EMaterialSetParameterValueFlags Flags = EMaterialSetParameterValueFlags::None);
	UE_API void SetVectorParameterValueInternal(const FMaterialParameterInfo& ParameterInfo, FLinearColor Value);
	UE_API void SetDoubleVectorParameterValueInternal(const FMaterialParameterInfo& ParameterInfo, FVector4d Value);
	UE_API bool SetVectorParameterByIndexInternal(int32 ParameterIndex, FLinearColor Value);
	UE_API bool SetScalarParameterByIndexInternal(int32 ParameterIndex, float Value);
	UE_API void SetScalarParameterValueInternal(const FMaterialParameterInfo& ParameterInfo, float Value, bool bUseAtlas = false, FScalarParameterAtlasInstanceData AtlasData = FScalarParameterAtlasInstanceData());
	UE_API void SetTextureParameterValueInternal(const FMaterialParameterInfo& ParameterInfo, class UTexture* Value);
	UE_API void SetTextureCollectionParameterValueInternal(const FMaterialParameterInfo& ParameterInfo, UTextureCollection* Value);
	UE_API void SetParameterCollectionParameterValueInternal(const FMaterialParameterInfo& ParameterInfo, UMaterialParameterCollection* Value);
	UE_API void SetRuntimeVirtualTextureParameterValueInternal(const FMaterialParameterInfo& ParameterInfo, URuntimeVirtualTexture* Value);
	UE_API void SetSparseVolumeTextureParameterValueInternal(const FMaterialParameterInfo& ParameterInfo, USparseVolumeTexture* Value);
	UE_API void SetFontParameterValueInternal(const FMaterialParameterInfo& ParameterInfo, UFont* FontValue, int32 FontPage);
	UE_API void SetToonProfileParameterValueInternal(const FMaterialParameterInfo& ParameterInfo, UToonProfile* Value);
	UE_API void SetMaterialCacheFieldParameterValueInternal(const FMaterialParameterInfo& ParameterInfo, UMaterialCacheField* Value);
	UE_API void ClearParameterValuesInternal(EMaterialInstanceClearParameterFlag Flags = EMaterialInstanceClearParameterFlag::AllNonStatic);

	/** Initialize the material instance's resources. */
	UE_API void InitResources();

	/** 
	 * Cache resource shaders for rendering on the given shader platform. 
	 * If a matching shader map is not found in memory or the DDC, a new one will be compiled.
	 * The results will be applied to this FMaterial in the renderer when they are finished compiling.
	 * Note: This modifies material variables used for rendering and is assumed to be called within a FMaterialUpdateContext!
	 */
	UE_API void CacheResourceShadersForRendering(EMaterialShaderPrecompileMode PrecompileMode = EMaterialShaderPrecompileMode::Default);
	UE_API void CacheResourceShadersForRendering(EMaterialShaderPrecompileMode PrecompileMode, FMaterialResourceDeferredDeletionArray& OutResourcesToFree);

private:
	/** First half of CacheResourceShadersForRendering, begins caching the static permutation resources of the active feature levels. */
	UE_API void BeginCacheResourceShadersForRendering(EMaterialShaderPrecompileMode PrecompileMode, FMaterialResourceDeferredDeletionArray& OutResourcesToFree);

	/** Second half of CacheResourceShadersForRendering, finishes caching whichever current static permutation resources were begun, recaches uniform expressions and initializes resources. */
	UE_API void FinishCacheResourceShadersForRendering();

	/** InitStaticPermutation without the cancellation of the pending caches of the instances derived from this one. */
	void InitStaticPermutationInternal(EMaterialShaderPrecompileMode PrecompileMode);

protected:

	/** Caches shader maps for an array of material resources. */
	UE_API void CacheShadersForResources(EShaderPlatform ShaderPlatform, const TArray<FMaterialResource*>& ResourcesToCache, EMaterialShaderPrecompileMode PrecompileMode = EMaterialShaderPrecompileMode::Default, const ITargetPlatform* TargetPlatform = nullptr);

#if WITH_EDITOR
	/** Initiates caching for this shader resource that will be finished when each material resource IsCompilationFinished returns true. */
	UE_API void BeginCacheShadersForResources(EShaderPlatform ShaderPlatform, const TArray<FMaterialResource*>& ResourcesToCache, EMaterialShaderPrecompileMode PrecompileMode = EMaterialShaderPrecompileMode::Default, const ITargetPlatform* TargetPlatform = nullptr);
#endif

	/** 
	 * Copies over material instance parameters from the base material given a material interface.
	 * This is a slow operation that is needed for the editor.
	 * @param Source silently ignores the case if 0
	 */
	UE_API void CopyMaterialInstanceParameters(UMaterialInterface* Source);

	// to share code between PostLoad() and PostEditChangeProperty()
	UE_API void PropagateDataToMaterialProxy();

	/** Allow resource to access private members. */
	friend class FMaterialInstanceRenderProxy;
	/** Editor-only access to private members. */
	friend class UMaterialEditingLibrary;
	/** Class that knows how to update MI's */
	friend class FMaterialUpdateContext;
	friend class FMaterialInstanceParameterUpdateContext;
	friend struct FMaterialInstanceBuildData;
	friend struct FMaterialInstanceConstantBuildData;
	friend struct FMaterialInstanceEditorEvents;
	friend struct FMaterialInstanceEngineData;
	friend struct FMaterialInstanceEngineExtension;
	friend struct FMaterialInstanceEngineProperties;
	friend struct FMaterialInstanceDynamicEngineData;
	friend struct UE::Materials::Private::FMaterialInstanceBuildAccess;
	friend struct UE::Materials::Private::FMaterialBuildEngineFixups;
	friend struct UE::Materials::Private::FMaterialInstanceCookAccess;
};

#undef UE_API
