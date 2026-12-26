// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreMinimal.h"
#include "UObject/ObjectMacros.h"
#include "MaterialValueType.h"
#if WITH_EDITOR
#include "Materials/MaterialExpressionScalarParameter.h"
#endif // WITH_EDITOR
#include "MaterialExpressionCurveAtlasRowParameter.generated.h"

#if WITH_EDITOR
UCLASS(collapsecategories, hidecategories=(Object, MaterialExpressionScalarParameter), MinimalAPI, Partial, ScriptPackage=Engine)
class UMaterialExpressionCurveAtlasRowParameter : public UMaterialExpressionScalarParameter
{
	GENERATED_UCLASS_BODY()

	UPROPERTY(EditAnywhere, Category=MaterialExpressionCurveAtlasRowParameter)
	TObjectPtr<class UCurveLinearColor> Curve;

	UPROPERTY(EditAnywhere, Category = MaterialExpressionCurveAtlasRowParameter)
	TObjectPtr<class UCurveLinearColorAtlas> Atlas;

	UPROPERTY()
	FExpressionInput InputTime;

	virtual bool IsUsedAsAtlasPosition() const override { return true; }
	virtual UObject* GetReferencedTexture() const override;
	virtual bool CanReferenceTexture() const override { return true; }

	virtual bool GetParameterValue(FMaterialParameterMetadata& OutMeta) const override;
	virtual bool SetParameterValue(const FName& Name, const FMaterialParameterMetadata& Meta, EMaterialExpressionSetParameterValueFlags Flags) override;

	virtual EMaterialValueType GetInputValueType(int32 InputIndex) override 
	{
		return MCT_Float;
	}

	virtual bool IsInputConnectionRequired(int32 InputIndex) const override { return true; }
	virtual void Build(FMaterialEmitter& Em) override;
	virtual void GetTexturesForceMaterialRecompile(TArray<UTexture *> &Textures) const override;
	virtual uint64 GetTexturesForceMaterialRecompileHash() const override;
	virtual bool CanEditChange(const FProperty* InProperty) const override;
	virtual void PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent) override;
	virtual void GetCaption(TArray<FString>& OutCaptions) const override 
	{
		OutCaptions.Empty();
		OutCaptions.Add(TEXT(""));
	}
//~ Begin UMaterialExpression Interface
	virtual FName GetInputName(int32 InputIndex) const override
	{
		return TEXT("CurveTime");
	}
};
#endif // WITH_EDITOR

