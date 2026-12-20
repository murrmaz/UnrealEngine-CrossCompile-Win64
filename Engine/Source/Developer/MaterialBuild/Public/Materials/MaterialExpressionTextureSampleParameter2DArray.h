// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.
#pragma once

#include "CoreMinimal.h"
#include "UObject/ObjectMacros.h"
#if WITH_EDITOR
#include "Materials/MaterialExpressionTextureSampleParameter.h"
#endif // WITH_EDITOR
#include "MaterialExpressionTextureSampleParameter2DArray.generated.h"

#define UE_API MATERIALBUILD_API

#if WITH_EDITOR
UCLASS(collapsecategories, hidecategories = Object, MinimalAPI, Partial, ScriptPackage=Engine)
class UMaterialExpressionTextureSampleParameter2DArray : public UMaterialExpressionTextureSampleParameter
{
	GENERATED_BODY()

public:

	// Begin UMaterialExpression Interface
	UE_API virtual void GetCaption(TArray<FString>& OutCaptions) const override;
	UE_API virtual void Build(FMaterialEmitter& Emitter) override;
	// End UMaterialExpression Interface

	// Begin UMaterialExpressionTextureSampleParameter Interface
	UE_API virtual bool TextureIsValid( UTexture* InTexture, FString& OutMessage) override;
	UE_API virtual bool IsAllowedIn(const UObject* MaterialOrFunction) const override;
	UE_API virtual const TCHAR* GetRequirements();
	// End UMaterialExpressionTextureSampleParameter Interface

	// Begin UMaterialExpressionTextureBase Interface
	UE_API virtual bool IsAllowedTextureAsset(const FAssetData& AssetData) const override;
	// End UMaterialExpressionTextureBase Interface
};
#endif // WITH_EDITOR

#undef UE_API
