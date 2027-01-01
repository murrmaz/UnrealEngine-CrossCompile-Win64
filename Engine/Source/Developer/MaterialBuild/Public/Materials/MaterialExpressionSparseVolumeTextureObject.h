// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreMinimal.h"
#include "UObject/ObjectMacros.h"

#if WITH_EDITOR
#include "Materials/MaterialExpressionSparseVolumeTextureBase.h"
#include "Materials/MaterialExpressionSparseVolumeTextureSample.h"
#endif // WITH_EDITOR
#include "MaterialExpressionSparseVolumeTextureObject.generated.h"

struct FPropertyChangedEvent;

#if WITH_EDITOR
UCLASS(collapsecategories, hidecategories = Object, MinimalAPI, Partial, ScriptPackage=Engine)
class UMaterialExpressionSparseVolumeTextureObject : public UMaterialExpressionSparseVolumeTextureBase
{
	GENERATED_UCLASS_BODY()

	virtual void PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent) override;
	//~ Begin UMaterialExpression Interface
	virtual void Build(FMaterialEmitter& Em) override;
	virtual void GetCaption(TArray<FString>& OutCaptions) const override;
	virtual EMaterialValueType GetOutputValueType(int32 OutputIndex) override;
	//~ End UMaterialExpression Interface
};

UCLASS(collapsecategories, hidecategories = (Object, MaterialExpressionTextureSample), MinimalAPI, Partial, ScriptPackage=Engine)
class UMaterialExpressionSparseVolumeTextureObjectParameter : public UMaterialExpressionSparseVolumeTextureSampleParameter
{
	GENERATED_UCLASS_BODY()

	//~ Begin UMaterialExpression Interface
	virtual void GetCaption(TArray<FString>& OutCaptions) const override;
	virtual void Build(FMaterialEmitter& Em) override;
	virtual EMaterialValueType GetOutputValueType(int32 OutputIndex) override;
	// This node doesn't sample, so it needs no shader map key for the sampling code.
	virtual void GetIncludeFilePaths(TSet<FString>& OutIncludeFilePaths) const override {}
	//~ End UMaterialExpression Interface
};
#endif // WITH_EDITOR
