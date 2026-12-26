// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.
#pragma once

#include "CoreMinimal.h"
#include "UObject/ObjectMacros.h"
#if WITH_EDITOR
#include "Materials/MaterialExpressionExternalCodeBase.h"
#endif // WITH_EDITOR
#include "MaterialExpressionFontSignedDistance.generated.h"

#if WITH_EDITOR
UCLASS(collapsecategories, hidecategories=Object, MinimalAPI, ScriptPackage=Engine)
class UMaterialExpressionFontSignedDistance : public UMaterialExpressionExternalCodeBase
{
	GENERATED_UCLASS_BODY()

	//~ Begin UMaterialExpression Interface
	virtual void GetCaption(TArray<FString>& OutCaptions) const override;
	//~ End UMaterialExpression Interface
};
#endif // WITH_EDITOR
