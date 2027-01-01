// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "MaterialValueType.h"
#if WITH_EDITOR
#include "Materials/MaterialExpressionCustomOutput.h"
#endif
#include "MaterialExpressionVertexInterpolator.generated.h"

#if WITH_EDITOR
UCLASS(MinimalAPI, Partial, ScriptPackage=Engine)
class UMaterialExpressionVertexInterpolator : public UMaterialExpressionCustomOutput
{
	GENERATED_UCLASS_BODY()

	UPROPERTY(meta = (RequiredInput = "true"))
	FExpressionInput Input;

	virtual void Build(FMaterialEmitter& Emitter) override;
	virtual void GetCaption(TArray<FString>& OutCaptions) const override;
	virtual void AnalyzeCachedData(IMaterialCachedExpressionAnalysis& Analysis) override;
	virtual EMaterialValueType GetInputValueType(int32 InputIndex) override;
	virtual EMaterialValueType GetOutputValueType(int32 OutputIndex) override;
	virtual bool HasCustomSourceOutput() override { return true; }

	virtual FExpressionInput* GetInput(int32 InputIndex) override;
	virtual FName GetInputName(int32 InputIndex) const override { return TEXT("VS"); }

	virtual FString GetFunctionName() const override { return TEXT("VertexInterpolator"); }

	int32				InterpolatorIndex;
	EMaterialValueType	InterpolatedType;
	int32				InterpolatorOffset;

	// Errors encountered during pre-translation to be appended if the interpolator is actually in-use
	TArray<TObjectPtr<UMaterialExpression>> CompileErrorExpressions;
	TArray<FString> CompileErrors;	
};
#endif // WITH_EDITOR
