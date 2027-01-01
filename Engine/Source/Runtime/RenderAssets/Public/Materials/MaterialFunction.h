// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreMinimal.h"
#include "UObject/ObjectMacros.h"
#include "UObject/Object.h"
#include "Misc/Guid.h"
#include "Templates/Casts.h"
#include "Materials/MaterialFunctionInterface.h"
#include "Materials/MaterialTranslatorProfile.h"
#include "StaticParameterSet.h"
#include "MaterialDomain.h"
#include "MaterialFunction.generated.h"

#define UE_API RENDERASSETS_API

class UMaterial;
class UMaterialExpression;
class UMaterialFunctionEditorOnlyData;
class UTexture;
struct FPropertyChangedEvent;

/**
 * A Material Function is a collection of material expressions that can be reused in different materials
 */
UCLASS(BlueprintType, hidecategories=object, MinimalAPI, Partial)
class UMaterialFunction : public UMaterialFunctionInterface
{
	GENERATED_UCLASS_BODY()

#if WITH_EDITORONLY_DATA
	UE_API UMaterialFunctionEditorOnlyData* GetEditorOnlyData();
	UE_API const UMaterialFunctionEditorOnlyData* GetEditorOnlyData() const;
#endif // WITH_EDITORONLY_DATA

	/** Legacy description retained for C++ and serialized asset compatibility. */
	UE_DEPRECATED(6.0, "Use GetDescriptionText() and SetDescriptionText() instead.")
	UPROPERTY()
	FString Description;

	/** Name of the function to be displayed on the node within the material editor instead of the asset name. */
	UPROPERTY(EditAnywhere, Category=MaterialFunction, AssetRegistrySearchable)
	FString UserExposedCaption;

	/** Whether to list this function in the material function library, which is a window in the material editor that lists categorized functions. */
	UPROPERTY(EditAnywhere, Category=MaterialFunction, AssetRegistrySearchable)
	uint8 bExposeToLibrary:1;

#if WITH_EDITORONLY_DATA
	UE_DEPRECATED(All, "bPrefixParameterNames has been deprecated.")
	UPROPERTY(meta = (DeprecatedProperty, DeprecationMessage = "bPrefixParameterNames has been deprecated."))
	uint8 bPrefixParameterNames_DEPRECATED:1;

	UE_DEPRECATED(5.8, "Experimental bEnableExecWire is no longer supported.")
	UPROPERTY(meta = (DeprecatedProperty, DeprecationMessage = "Experimental bEnableExecWire is no longer supported."))
	uint8 bEnableExecWire_DEPRECATED : 1;
#endif // WITH_EDITORONLY_DATA

#if WITH_EDITORONLY_DATA
	/** 
	 * Categories that this function belongs to in the material function library.  
	 * Ideally categories should be chosen carefully so that there are not too many.
	 */
	UPROPERTY(AssetRegistrySearchable)
	TArray<FString> LibraryCategories_DEPRECATED;

	/** 
	 * Categories that this function belongs to in the material function library.  
	 * Ideally categories should be chosen carefully so that there are not too many.
	 */
	UPROPERTY(EditAnywhere, Category=MaterialFunction, AssetRegistrySearchable)
	TArray<FText> LibraryCategoriesText;
#endif

#if WITH_EDITORONLY_DATA
private:
	/** Transient flag used to track re-entrance in recursive functions like IsDependent. */
	UPROPERTY(transient)
	uint8 bReentrantFlag:1;
#endif // WITH_EDITORONLY_DATA

public:
	//~ Begin UObject Interface.
#if WITH_EDITOR
	virtual void PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent) override;
	virtual void BeginCacheForCookedPlatformData(const ITargetPlatform* TargetPlatform) override;
#endif // WITH_EDITOR
	virtual void PreSave(FObjectPreSaveContext ObjectSaveContext) override;
	virtual void Serialize(FArchive& Ar) override;
	virtual void PostDuplicate(bool bDuplicateForPIE) override;
	virtual void PostLoad() override;
	virtual void GetAssetRegistryTags(FAssetRegistryTagsContext Context) const override;
#if WITH_EDITORONLY_DATA
	static void DeclareConstructClasses(TArray<FTopLevelAssetPath>& OutConstructClasses, const UClass* SpecificSubclass);
#endif
	//~ End UObject Interface.

	void SetMaterialFunctionUsage(EMaterialFunctionUsage Usage) { MaterialFunctionUsage = Usage; }

	//~ Begin UMaterialFunctionInterface interface
	virtual EMaterialFunctionUsage GetMaterialFunctionUsage() override { return MaterialFunctionUsage; }

#if WITH_EDITOR
	/** Sets the localized description displayed wherever this function is used. */
	void SetDescriptionText(const FText& InDescriptionText)
	{
		DescriptionText = InDescriptionText;
	}

	virtual const FText& GetDescriptionText() const override
	{
		return DescriptionText;
	}

	virtual void ForceRecompileForRendering(FMaterialUpdateContext& UpdateContext, UMaterial* InPreviewMaterial) override;
#endif

#if WITH_EDITORONLY_DATA
	/** Returns If returns an empty string, use the default class name for the material function. Otherwise, the string will be the name shown when the function is exposed to users in the material graph as a node, or from the contextual menu when searching for nodes. */
	virtual FString GetUserExposedCaption() const override { return UserExposedCaption; }

#endif // WITH_EDITORONLY_DATA

#if WITH_EDITOR
	virtual UMaterialInterface* GetPreviewMaterial() override;
#endif

	virtual UMaterialFunction* GetBaseFunction(FMFRecursionGuard RecursionGuard = FMFRecursionGuard()) override { return this; }
	virtual const UMaterialFunction* GetBaseFunction(FMFRecursionGuard RecursionGuard = FMFRecursionGuard()) const override { return this; }
	virtual UMaterialFunctionInterface* GetBaseFunctionInterface() override { return this; }
	virtual const UMaterialFunctionInterface* GetBaseFunctionInterface() const override { return this; }
#if WITH_EDITORONLY_DATA
	UE_API virtual TConstArrayView<TObjectPtr<UMaterialExpression>> GetExpressions() const override;
#endif // WITH_EDITORONLY_DATA
	//~ End UMaterialFunctionInterface interface


#if WITH_EDITOR
	virtual bool GetReentrantFlag() const override { return bReentrantFlag; }
	virtual void SetReentrantFlag(bool bIsReentrant) override { bReentrantFlag = bIsReentrant; }

	virtual bool IsUsingNewHLSLGenerator() const override;
#endif // WITH_EDITOR

private:
#if WITH_EDITORONLY_DATA
	/** Localized editor tooltip; excluded from cooked packages. */
	UPROPERTY(EditAnywhere, Category=MaterialFunction, meta=(DisplayName="Description", ScriptName="Description;DescriptionText"))
	FText DescriptionText;
#endif // WITH_EDITORONLY_DATA
};

#undef UE_API
