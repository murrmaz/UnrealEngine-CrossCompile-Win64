// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.


#pragma once

#include "CoreMinimal.h"
#include "UObject/ObjectMacros.h"
#if WITH_EDITOR
#include "MaterialExpressionIO.h"
#include "Materials/MaterialExpression.h"
#endif
#include "MaterialExpressionHairColor.generated.h"

#if WITH_EDITOR
UCLASS(MinimalAPI, Partial, ScriptPackage=Engine)
class UMaterialExpressionHairColor : public UMaterialExpression
{
	GENERATED_UCLASS_BODY()

	/** Control the concentration of melanin in hair. Value is normalize over the plausible range of human hair.*/
	UPROPERTY(meta = (RequiredInput = "false", ClampMin = "0.0", ClampMax = "1.0", UIMin = "0.0", UIMax = "1.0"))
	FExpressionInput Melanin;

	/** Control the redness tint of the hair. Value is normalize over the plausible range of human hair.*/
	UPROPERTY(meta = (RequiredInput = "false", ClampMin = "0.0", ClampMax = "1.0", UIMin = "0.0", UIMax = "1.0"))
	FExpressionInput Redness;

	/** Control the dyeing color of the hair. By default there is no dyeing color.*/
	UPROPERTY(meta = (RequiredInput = "false", ClampMin = "0.0", ClampMax = "1.0", UIMin = "0.0", UIMax = "1.0"))
	FExpressionInput DyeColor;

	//~ Begin UMaterialExpression Interface
	virtual void Build(FMaterialEmitter& Emitter) override;
	virtual void GetCaption(TArray<FString>& OutCaptions) const override;
	//~ End UMaterialExpression Interface
};
#endif // WITH_EDITOR
