// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreMinimal.h"
#include "MaterialRecursionGuard.h"
#include "Materials/MaterialParameters.h"
#include "Misc/Guid.h"
#include "StaticParameterSet.h"
#include "Templates/Casts.h"
#include "UObject/Object.h"
#include "UObject/ObjectMacros.h"

#include "MaterialFunctionInterface.generated.h"

#define UE_API RENDERASSETS_API

class UMaterial;
class UMaterialFunction;
class UMaterialFunctionInterfaceEditorOnlyData;
class UTexture;
struct FPropertyChangedEvent;
class FMaterialUpdateContext;
class UMaterialInterface;
class UMaterialExpression;
struct FFunctionExpressionOutput;
class UMaterialParameterCollection;

/** Usage set on a material function determines feature compatibility and validation. */
UENUM()
enum class EMaterialFunctionUsage : uint8
{
	Default,
	MaterialLayer,
	MaterialLayerBlend
};

#define DEFAULT_SUBSTRATE_MATERIALLAYERBLEND_PATH TEXT("/Engine/EngineMaterials/Blends/MLB_Horizontal")

using FMFRecursionGuard = TMaterialRecursionGuard<class UMaterialFunctionInterface>;

/**
 * A Material Function is a collection of material expressions that can be reused in different materials
 */
UCLASS(BlueprintType, abstract, hidecategories=object, MinimalAPI, Partial)
class UMaterialFunctionInterface : public UObject
{
	GENERATED_BODY()

#if WITH_EDITORONLY_DATA
public:
	// The editor-only data object, which MaterialBuild's FMaterialFunctionInterfaceEditorOnly partial holds. Null without MaterialBuild.
	UE_API UMaterialFunctionInterfaceEditorOnlyData* GetEditorOnlyData();
	UE_API const UMaterialFunctionInterfaceEditorOnlyData* GetEditorOnlyData() const;
#endif // WITH_EDITORONLY_DATA

public:

	//~ Begin UObject Interface.
	UE_API virtual void PostInitProperties() override;
	UE_API virtual void PostDuplicate(bool bDuplicateForPIE) override;
	UE_API virtual void PostLoad() override;
#if WITH_EDITORONLY_DATA
	UE_API static void DeclareConstructClasses(TArray<FTopLevelAssetPath>& OutConstructClasses, const UClass* SpecificSubclass);
#endif

	UE_API virtual void GetAssetRegistryTags(FAssetRegistryTagsContext Context) const override;

#if WITH_EDITOR
	UE_API virtual void PreEditChange(FProperty* PropertyAboutToChange) override;
	UE_API virtual void PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent) override;
	UE_API virtual bool Modify(bool bAlwaysMarkDirty = true) override;
#endif
	UE_API virtual bool Rename(const TCHAR* NewName = nullptr, UObject* NewOuter = nullptr, ERenameFlags Flags = REN_None) override;
	//~ End UObject Interface.

	/** Used by materials using this function to know when to recompile. */
	UPROPERTY()
	FGuid StateId;

protected:
	/** The intended usage of this function, required for material layers. */
	UPROPERTY(AssetRegistrySearchable)
	EMaterialFunctionUsage MaterialFunctionUsage = EMaterialFunctionUsage::Default;

public:
	virtual EMaterialFunctionUsage GetMaterialFunctionUsage()
		PURE_VIRTUAL(UMaterialFunctionInterface::GetMaterialFunctionUsage,return EMaterialFunctionUsage::Default;);

	/** Returns whether this function is a final function instance whose static parameters cannot be overridden by descendants. */
	virtual bool IsFinal() const { return false; }

#if WITH_EDITOR
	virtual void UpdateFromFunctionResource()
		PURE_VIRTUAL(UMaterialFunctionInterface::UpdateFromFunctionResource,);

	virtual void GetInputsAndOutputs(TArray<struct FFunctionExpressionInput>& OutInputs, TArray<struct FFunctionExpressionOutput>& OutOutputs) const
		PURE_VIRTUAL(UMaterialFunctionInterface::GetInputsAndOutputs,);

	UE_API virtual void ForceRecompileForRendering(FMaterialUpdateContext& UpdateContext, UMaterial* InPreviewMaterial);
#endif

	virtual bool ValidateFunctionUsage(class FMaterialCompiler* Compiler, const FFunctionExpressionOutput& Output)
		PURE_VIRTUAL(UMaterialFunctionInterface::ValidateFunctionUsage,return false;);

#if WITH_EDITOR
	virtual int32 Compile(class FMaterialCompiler* Compiler, const struct FFunctionExpressionOutput& Output)
		PURE_VIRTUAL(UMaterialFunctionInterface::Compile,return INDEX_NONE;);

	virtual void LinkIntoCaller(const TArray<FFunctionExpressionInput>& CallerInputs)
		PURE_VIRTUAL(UMaterialFunctionInterface::LinkIntoCaller,);

	virtual void UnlinkFromCaller()
		PURE_VIRTUAL(UMaterialFunctionInterface::UnlinkFromCaller,);
#endif

#if WITH_EDITORONLY_DATA
	/** @return true if this function is dependent on the passed in function, directly or indirectly. */
	virtual bool IsDependent(UMaterialFunctionInterface* OtherFunction)
		PURE_VIRTUAL(UMaterialFunctionInterface::IsDependent,return false;);

	/**
	 * Iterates all functions that this function is dependent on, directly or indrectly.
	 *
	 * @param Predicate a visitor predicate returning true to continue iteration, false to break
	 *
	 * @return true if all dependent functions were visited, false if the Predicate did break iteration
	 */
	virtual bool IterateDependentFunctions(TFunctionRef<bool(UMaterialFunctionInterface*)> Predicate) const
		PURE_VIRTUAL(UMaterialFunctionInterface::IterateDependentFunctions,return false;);

	/** Returns an array of the functions that this function is dependent on, directly or indirectly. */
	virtual void GetDependentFunctions(TArray<UMaterialFunctionInterface*>& DependentFunctions) const
		PURE_VIRTUAL(UMaterialFunctionInterface::GetDependentFunctions,);

	/**
	 * Returns whether this is a function instance. If it is, OutParent is the function it derives from as edited, which can be
	 * null, rather than the cached base function.
	 */
	virtual bool GetParentFunction(UMaterialFunctionInterface*& OutParent) const { return false; }

	/** Returns If returns an empty string, use the default class name for the material function. Otherwise, the string will be the name shown when the function is exposed to users in the material graph as a node, or from the contextual menu when searching for nodes. */
	virtual FString GetUserExposedCaption() const { return TEXT(""); }
#endif // WITH_EDITORONLY_DATA

#if WITH_EDITOR
	virtual UMaterialInterface* GetPreviewMaterial()
		PURE_VIRTUAL(UMaterialFunctionInterface::GetPreviewMaterial,return nullptr;);

	virtual void UpdateInputOutputTypes()
		PURE_VIRTUAL(UMaterialFunctionInterface::UpdateInputOutputTypes,);

	/** Checks whether a Material Function is arranged in the old style, with inputs flowing from right to left */
	virtual bool HasFlippedCoordinates() const
		PURE_VIRTUAL(UMaterialFunctionInterface::HasFlippedCoordinates,return false;);
#endif

#if WITH_EDITORONLY_DATA
	UPROPERTY(AssetRegistrySearchable)
	uint64 CombinedInputTypes;

	UPROPERTY(AssetRegistrySearchable)
	uint64 CombinedOutputTypes;
#endif
	
	virtual UMaterialFunction* GetBaseFunction(FMFRecursionGuard RecursionGuard = FMFRecursionGuard())
		PURE_VIRTUAL(UMaterialFunction::GetBaseFunction,return nullptr;);

	virtual const UMaterialFunction* GetBaseFunction(FMFRecursionGuard RecursionGuard = FMFRecursionGuard()) const
		PURE_VIRTUAL(UMaterialFunction::GetBaseFunction,return nullptr;);

	/** Returns GetBaseFunction() as a UMaterialFunctionInterface, useful if MaterialFunction.h hasn't been included yet, and implicit conversion to UMaterialInterface isn't availiable */
	UE_API virtual UMaterialFunctionInterface* GetBaseFunctionInterface();
	UE_API virtual const UMaterialFunctionInterface* GetBaseFunctionInterface() const;

#if WITH_EDITORONLY_DATA
	UE_API virtual TConstArrayView<TObjectPtr<UMaterialExpression>> GetExpressions() const;
#endif // WITH_EDITORONLY_DATA

#if WITH_EDITOR
	UE_DEPRECATED(6.0, "Use GetDescriptionText() instead.")
	UE_API const FString& GetDescription() const;

	/** Returns the localized description of the base function, or empty text if there is no base function. */
	UE_API virtual const FText& GetDescriptionText() const;

	UE_API virtual bool GetReentrantFlag() const;
	UE_API virtual void SetReentrantFlag(bool bIsReentrant);
#endif // WITH_EDITOR

public:

#if WITH_EDITOR
	UE_API virtual bool GetParameterOverrideValue(EMaterialParameterType Type, const FName& ParameterName, FMaterialParameterMetadata& OutValue, FMFRecursionGuard RecursionGuard = FMFRecursionGuard()) const;

	virtual bool IsUsingNewHLSLGenerator() const { return false; }
#endif // WITH_EDITOR
};

#undef UE_API
