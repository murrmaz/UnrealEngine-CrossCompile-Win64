// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreMinimal.h"
#include "UObject/ObjectMacros.h"
#include "MaterialValueType.h"
#include "Materials/MaterialExpressionChannelMaskParameterColor.h"
#if WITH_EDITOR
#include "Materials/MaterialExpressionVectorParameter.h"
#endif // WITH_EDITOR
#include "MaterialExpressionChannelMaskParameter.generated.h"

#if WITH_EDITOR
UCLASS(collapsecategories, hidecategories=(Object, MaterialExpressionVectorParameter), MinimalAPI, Partial, ScriptPackage=Engine)
class UMaterialExpressionChannelMaskParameter : public UMaterialExpressionVectorParameter
{
	GENERATED_UCLASS_BODY()

	UPROPERTY(EditAnywhere, Category=MaterialExpressionChannelMaskParameter)
	TEnumAsByte<EChannelMaskParameterColor::Type> MaskChannel = EChannelMaskParameterColor::Red;

	UPROPERTY()
	FExpressionInput Input;

	virtual bool GetParameterValue(FMaterialParameterMetadata& OutMeta) const override
	{
		if (Super::GetParameterValue(OutMeta))
		{
			OutMeta.bUsedAsChannelMask = true;
			return true;
		}
		return false;
	}

	virtual bool SetParameterValue(FName InParameterName, FLinearColor InValue, EMaterialExpressionSetParameterValueFlags Flags) override;
	virtual void PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent) override;

	virtual void Build(FMaterialEmitter& Emitter) override;
	virtual void GetCaption(TArray<FString>& OutCaptions) const override;
	virtual void GetExpressionToolTip(TArray<FString>& OutToolTip) override;

	virtual bool IsInputConnectionRequired(int32 InputIndex) const override {return true;}
	virtual EMaterialValueType GetInputValueType(int32 InputIndex) override {return MCT_Float4;}

	virtual bool IsUsedAsChannelMask() const override {return true;}
};
#endif // WITH_EDITOR
