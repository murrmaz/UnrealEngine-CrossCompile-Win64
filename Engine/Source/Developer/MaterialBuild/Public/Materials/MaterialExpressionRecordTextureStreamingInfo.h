// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#if WITH_EDITOR
#include "Materials/MaterialExpression.h"
#endif // WITH_EDITOR
#include "MaterialExpressionRecordTextureStreamingInfo.generated.h"

#if WITH_EDITOR
/** Adds functionality to record the material UV scales for use by the automatic texture streaming system. */
UCLASS(collapsecategories, hidecategories=Object, MinimalAPI, Partial, ScriptPackage=Engine)
class UMaterialExpressionRecordTextureStreamingInfo : public UMaterialExpression
{
	GENERATED_UCLASS_BODY()

	/** A texture object that will be sampled. */
	UPROPERTY(meta = (RequiredInput = "true"))
	FExpressionInput TextureObject;

	/** The texture coordinates that we expect to use when sampling the texture object. */
	UPROPERTY(meta = (RequiredInput = "true"))
	FExpressionInput Coordinates;

	virtual FExpressionInput* GetInput(int32 InputIndex) override;
	virtual EMaterialValueType GetInputValueType(int32 InputIndex) override;
	virtual EMaterialValueType GetOutputValueType(int32 OutputIndex) override;
	virtual void GetCaption(TArray<FString>& OutCaptions) const override;
	virtual void GetExpressionToolTip(TArray<FString>& OutToolTip) override;
	virtual void Build(FMaterialEmitter& Em) override;
};
#endif // WITH_EDITOR
