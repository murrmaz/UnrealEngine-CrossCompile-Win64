// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.


#pragma once

#include "CoreMinimal.h"
#include "Materials/MaterialExposedTextureProperty.h"
#include "UObject/ObjectMacros.h"
#if WITH_EDITOR
#include "MaterialExpressionIO.h"
#include "Materials/MaterialExpression.h"
#endif // WITH_EDITOR
#include "MaterialExpressionTextureProperty.generated.h"

class UTexture;

#if WITH_EDITOR
UCLASS(collapsecategories, hidecategories=Object, MinimalAPI, Partial, ScriptPackage=Engine)
class UMaterialExpressionTextureProperty : public UMaterialExpression
{
	GENERATED_UCLASS_BODY()

	UPROPERTY(meta = (RequiredInput = "false", ToolTip = "Texture Object to access the property from."))
	FExpressionInput TextureObject;
	
	/** Texture property to be accessed */
	UPROPERTY(EditAnywhere, Category=UMaterialExpressionTextureProperty, meta=(DisplayName = "Texture Property", ShowAsInputPin = "Advanced"))
	TEnumAsByte<EMaterialExposedTextureProperty> Property = TMTM_TextureSize;
	
	//~ Begin UMaterialExpression Interface
	virtual void Build(FMaterialEmitter& Emitter) override;
	virtual void GetTexturesForceMaterialRecompile(TArray<UTexture *> &Textures) const override;
	virtual uint64 GetTexturesForceMaterialRecompileHash() const override;
	
	virtual void GetCaption(TArray<FString>& OutCaptions) const override;
	virtual EMaterialValueType GetInputValueType(int32 InputIndex) override;
	virtual bool MatchesSearchQuery(const TCHAR* SearchQuery) override;

	//~ End UMaterialExpression Interface
};
#endif // WITH_EDITOR
