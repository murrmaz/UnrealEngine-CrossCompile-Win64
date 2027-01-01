// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreMinimal.h"
#include "UObject/ObjectMacros.h"
#include "Materials/MaterialLayersFunctions.h"
#if WITH_EDITOR
#include "MaterialExpressionIO.h"
#include "Materials/MaterialExpression.h"
#endif
#include "MaterialExpressionMaterialAttributeLayers.generated.h"

#define UE_API MATERIALBUILD_API

class FMaterialCompiler;
class UMaterialAggregate;
class UMaterialFunctionInterface;
class UMaterialInterface;
class UMaterialExpressionMaterialFunctionCall;
struct FFunctionExpressionInput;
struct FMaterialParameterInfo;
enum EFunctionInputType : int;

namespace UE::MaterialLayers
{
	struct FLayerSignature;
}

/**
* These defines are for tracking the required number of inputs / outputs for blends rather than the values being
* hard coded throughout the layer functions and expressions code
*/
constexpr int8 AcceptableNumLayerMAInputs = 1;
constexpr int8 AcceptableNumBlendMAInputs = 2;
constexpr int8 AcceptableNumLayerBlendMAOutputs = 1;

#if WITH_EDITOR
UCLASS(hidecategories=Object, MinimalAPI, Partial, ScriptPackage=Engine)
class UMaterialExpressionMaterialAttributeLayers : public UMaterialExpression
{
	GENERATED_UCLASS_BODY()

	UPROPERTY()
	FMaterialAttributesInput Input;

	UPROPERTY()
	FExpressionInput ReadOnly;
	
	UPROPERTY(EditAnywhere, Category=Layers)
	FMaterialLayersFunctions DefaultLayers;

	/** Type of the Input pin and of the output. Empty means MaterialAttributes. New material translator only. */
	UPROPERTY(EditAnywhere, Category = Layers)
	TObjectPtr<UMaterialAggregate> PayloadAggregate;

	/** Type of the optional ReadOnly pin, passed to every layer and blend that declares a read-only input. New material translator only. */
	UPROPERTY(EditAnywhere, Category = Layers)
	TObjectPtr<UMaterialAggregate> ReadOnlyAggregate;

	UE_API UE::MaterialLayers::FLayerSignature GetSignature() const;
	/** True when the ReadOnly pin is declared and connected. A connection left on a pin whose aggregate was cleared does not count. */
	UE_API bool IsReadOnlyInputActive() const;
	/**
	 * The first layers node among the top-level expressions of InMaterial's base material, or null. Material functions are not searched.
	 * Callers treat null as "no constraint" on the layer and blend functions.
	 */
	UE_API static UMaterialExpressionMaterialAttributeLayers* FindInMaterial(UMaterialInterface const* InMaterial);

	const TArray<UMaterialFunctionInterface*>& GetLayers() const
	{
		return ParamLayers ? ParamLayers->Layers : DefaultLayers.Layers;
	}

	const TArray<UMaterialFunctionInterface*>& GetBlends() const
	{
		return ParamLayers ? ParamLayers->Blends : DefaultLayers.Blends;
	}

	const TArray<FText>& GetLayerNames() const
	{
		return ParamLayers ? ParamLayers->EditorOnly.LayerNames : DefaultLayers.EditorOnly.LayerNames;
	}

	const TArray<bool>& GetShouldFilterLayers() const
	{
		return ParamLayers ? ParamLayers->EditorOnly.RestrictToLayerRelatives : DefaultLayers.EditorOnly.RestrictToLayerRelatives;
	}

	const TArray<bool>& GetShouldFilterBlends() const
	{
		return ParamLayers ? ParamLayers->EditorOnly.RestrictToBlendRelatives : DefaultLayers.EditorOnly.RestrictToBlendRelatives;
	}

	const TArray<FGuid>& GetLayerGuids() const
	{
		return ParamLayers ? ParamLayers->EditorOnly.LayerGuids : DefaultLayers.EditorOnly.LayerGuids;
	}

	const TArray<bool>& GetLayerStates() const
	{
		return ParamLayers ? ParamLayers->EditorOnly.LayerStates : DefaultLayers.EditorOnly.LayerStates;
	}

	UPROPERTY(Transient)
	TArray<TObjectPtr<UMaterialExpressionMaterialFunctionCall>> LayerCallers;

	UPROPERTY(Transient)
	int32 NumActiveLayerCallers = 0;

	UPROPERTY(Transient)
	TArray<TObjectPtr<UMaterialExpressionMaterialFunctionCall>> BlendCallers;

	UPROPERTY(Transient)
	int32 NumActiveBlendCallers = 0;

	UPROPERTY(Transient)
	TObjectPtr<UMaterialExpressionMaterialFunctionCall> OutputCaller;

	UPROPERTY(Transient)
	bool bIsLayerGraphBuilt = false;

	//~ Begin UObject Interface
	virtual void PostLoad() override;
	virtual void PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent) override;
	//~ Begin UObject Interface

	UE_API void OverrideLayerGraph(const FMaterialLayersFunctions* OverrideLayers);

	// Exported for tests that build a stack without loading or editing the expression.
	UE_API void RebuildLayerGraph(bool bReportErrors);

	UE_API static void LogError(FMaterialCompiler* Compiler, const TCHAR* Format, ...);
	UE_API bool ValidateLayerConfiguration(FMaterialCompiler* Compiler, bool bReportErrors);
	// Structural validation against an explicit layers stack, without consulting the cached ParamLayers/DefaultLayers.
	// When OutErrors is set it also receives each error message, whatever bReportErrors is.
	UE_API bool ValidateLayerConfiguration(const FMaterialLayersFunctions& InLayers, FMaterialCompiler* Compiler, bool bReportErrors, TArray<FString>* OutErrors = nullptr) const;

	struct FBlendCallerMAInputs
	{
		FFunctionExpressionInput* Bottom = nullptr;
		FFunctionExpressionInput* Top    = nullptr;
	};

	// Resolve the payload slots (MaterialAttributes or aggregate, never the read-only input) in a blend caller's FunctionInputs that should receive the Bottom and Top expressions.
	// Exported for tests.
	UE_API static FBlendCallerMAInputs ResolveBlendCallerMAInputs(UMaterialExpressionMaterialFunctionCall* Blend);

	// Same, for the function inputs of a blend function (UMaterialFunctionInterface::GetInputsAndOutputs).
	static FBlendCallerMAInputs ResolveBlendCallerMAInputs(TArrayView<FFunctionExpressionInput> BlendFunctionInputs);

	UE_API bool IterateDependentFunctions(TFunctionRef<bool(UMaterialFunctionInterface*)> Predicate) const;
	void GetDependentFunctions(TArray<UMaterialFunctionInterface*>& DependentFunctions) const;

	//~ Begin UMaterialExpression Interface
	virtual void Build(FMaterialEmitter& Em) override;
	virtual void GetCaption(TArray<FString>& OutCaptions) const override;
	virtual void AnalyzeCachedData(IMaterialCachedExpressionAnalysis& Analysis) override;
	virtual FCacheAttemptDependency GetCacheAttemptDependency() const override { return { .DefaultLayers = &DefaultLayers }; }
	virtual void GetExpressionToolTip(TArray<FString>& OutToolTip) override;
	virtual FName GetInputName(int32 InputIndex) const override;
	virtual FExpressionInput* GetInput(int32 InputIndex) override;
	UE_DEPRECATED_OVERRIDE(5.5, "Use FExpressionInputIterator instead or GetInput() directly.")
	virtual TArrayView<FExpressionInput*> GetInputsView() override;
	virtual bool IsInputConnectionRequired(int32 InputIndex) const override {return false;}
	virtual EMaterialValueType GetInputValueType(int32 InputIndex) override;
	virtual EMaterialValueType GetOutputValueType(int32 OutputIndex) override;
	virtual bool IsResultMaterialAttributes(int32 OutputIndex, TMaterialRecursionGuard<UMaterialExpression> RecursionGuard) override;
	virtual bool IsResultSubstrateMaterial(int32 OutputIndex, TMaterialRecursionGuard<UMaterialExpression> RecursionGuard) override {return false;}
	//~ End UMaterialExpression Interface

protected:
	/** Internal pointer to parameter-driven layer graph */
	const FMaterialLayersFunctions* ParamLayers = nullptr;
};

/** An extra input pin of the removed Layer Stack expression. Kept so saved graphs still load with their connections. */
USTRUCT(Experimental, ScriptPackage=Engine)
struct FMaterialLayerInput : public FExpressionInput
{
	GENERATED_BODY()

	UPROPERTY()
	TEnumAsByte<EFunctionInputType> InputType;

	FMaterialLayerInput();

	FString GetInputName() const;
};

/**
 * The experimental Layer Stack expression has been removed. This shell only exists so materials that still contain it
 * load with their layers, filter sets and connections intact, and fail translation with an error asking for a
 * Material Attribute Layers node instead.
 */
UCLASS(hidecategories = Object, MinimalAPI, Experimental, ScriptPackage = Engine, meta = (Private))
class UMaterialExpressionLayerStack : public UMaterialExpressionMaterialAttributeLayers
{
	GENERATED_BODY()

public:
	UPROPERTY()
	TArray<FMaterialLayerInput> LayerInputs;

	UPROPERTY(VisibleAnywhere, Category = AvailableFunctions)
	TSet<TObjectPtr<UMaterialFunctionInterface>> AvailableLayers;

	UPROPERTY(VisibleAnywhere, Category = AvailableFunctions)
	TSet<TObjectPtr<UMaterialFunctionInterface>> AvailableBlends;

	/** Reported by both translators and shown as the node tooltip. */
	static constexpr TCHAR const* RemovedError = TEXT("Layer Stack has been removed. Replace it with a Material Attribute Layers node.");

	//~ Begin UMaterialExpression Interface
	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
	virtual void Build(FMaterialEmitter& Em) override;
	virtual void GetCaption(TArray<FString>& OutCaptions) const override;
	virtual void GetExpressionToolTip(TArray<FString>& OutToolTip) override;
	virtual FName GetInputName(int32 InputIndex) const override;
	virtual FExpressionInput* GetInput(int32 InputIndex) override;
	UE_DEPRECATED_OVERRIDE(5.5, "Use FExpressionInputIterator instead or GetInput() directly.")
	virtual TArrayView<FExpressionInput*> GetInputsView() override;
	virtual EMaterialValueType GetInputValueType(int32 InputIndex) override;
	//~ End UMaterialExpression Interface
};
#endif // WITH_EDITOR

#undef UE_API
