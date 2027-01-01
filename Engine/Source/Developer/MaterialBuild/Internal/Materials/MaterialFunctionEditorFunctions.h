// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Materials/MaterialFunction.h"
#include "Materials/MaterialFunctionInterfaceEditorFunctions.h"

#include "MaterialFunctionEditorFunctions.generated.h"

#if WITH_EDITOR
/**
 * The editor steps of UMaterialFunction that read its expression graph: its load fixups, its inputs and outputs and the functions it
 * calls.
 */
UPARTIAL(UMaterialFunction)
struct FMaterialFunctionEditorFunctions : public FMaterialFunctionInterfaceEditorFunctions
{
	GENERATED_BODY()

	virtual void SerializeEditor(FArchive& Ar) override;
	virtual void PreSaveEditorOnly() override;
	virtual void PostLoadEditorOnly() override;
	virtual void PostLoadLegacyBlendInputs() override;
	virtual void UpdateInputOutputTypes() override;
	virtual void UpdateDependentFunctionCandidates() override;
	virtual void UpdateFromFunctionResource() override;
	virtual void RefreshCallNodesForCook() override;
	virtual void GetInputsAndOutputs(TArray<FFunctionExpressionInput>& OutInputs, TArray<FFunctionExpressionOutput>& OutOutputs) const override;
	virtual void LinkIntoCaller(const TArray<FFunctionExpressionInput>& CallerInputs) override;
	virtual void UnlinkFromCaller() override;
	virtual bool IsDependent(UMaterialFunctionInterface* OtherFunction) override;
	virtual bool IterateDependentFunctions(TFunctionRef<bool(UMaterialFunctionInterface*)> Predicate) const override;
	virtual bool HasFlippedCoordinates() const override;
};
#endif // WITH_EDITOR
