// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Materials/MaterialFunctionInstance.h"
#include "Materials/MaterialFunctionInterfaceEditorFunctions.h"

#include "MaterialFunctionInstanceEditorFunctions.generated.h"

#if WITH_EDITOR
/**
 * The editor steps of UMaterialFunctionInstance. The graph is the parent's, so what reads it goes to the parent. The instance adds its
 * parameter values, the rule for final instances, asset registry tags and validation.
 */
UPARTIAL(UMaterialFunctionInstance)
struct FMaterialFunctionInstanceEditorFunctions : public FMaterialFunctionInterfaceEditorFunctions
{
	GENERATED_BODY()

	virtual void PostLoadEditorOnly() override;
	virtual void UpdateInputOutputTypes() override;
	virtual void UpdateFromFunctionResource() override;
	virtual void GetInputsAndOutputs(TArray<FFunctionExpressionInput>& OutInputs, TArray<FFunctionExpressionOutput>& OutOutputs) const override;
	virtual void LinkIntoCaller(const TArray<FFunctionExpressionInput>& CallerInputs) override;
	virtual void UnlinkFromCaller() override;
	virtual bool HasFlippedCoordinates() const override;
	virtual void EnforceFinal() override;
	virtual void EnforceFinalOnDescendants() override;
	virtual void RecompileAfterFinalChange() override;
	virtual bool GetParameterOverrideValue(EMaterialParameterType Type, const FName& ParameterName, FMaterialParameterMetadata& OutValue, FMFRecursionGuard RecursionGuard) const override;

	// UObject hooks, called by the material function interface
	void PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent);
	void GetAssetRegistryTags(FAssetRegistryTagsContext Context) const;
	EDataValidationResult IsDataValid(FDataValidationContext& Context) const;
};
#endif // WITH_EDITOR
