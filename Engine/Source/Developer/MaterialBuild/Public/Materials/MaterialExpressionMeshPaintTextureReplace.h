// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#if WITH_EDITOR
#include "Materials/MaterialExpression.h"
#endif // WITH_EDITOR
#include "MaterialExpressionMeshPaintTextureReplace.generated.h"

#if WITH_EDITOR
UCLASS(collapsecategories, hidecategories = Object, MinimalAPI, Partial, ScriptPackage=Engine)
class UMaterialExpressionMeshPaintTextureReplace : public UMaterialExpression
{
	GENERATED_UCLASS_BODY()

	UPROPERTY(meta = (RequiredInput = "true", ToolTip = "Input will be used when no valid MeshPaintTexture is available"))
	FExpressionInput Default;

	UPROPERTY(meta = (RequiredInput = "true", ToolTip = "Input will be used when a valid MeshPaintTexture is available"))
	FExpressionInput MeshPaintTexture;

	//~ Begin UMaterialExpression Interface
	virtual void Build(FMaterialEmitter& Emitter) override;
	virtual FBuildParams GetBuildParams() const override { return UMaterialExpression::GetBuildParams().EnableOnDemandInputRequest(); }
	virtual void GetCaption(TArray<FString>& OutCaptions) const override;
	virtual void GetExpressionToolTip(TArray<FString>& OutToolTip) override;
	//~ End UMaterialExpression Interface
};
#endif // WITH_EDITOR
