// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.


#pragma once

#include "CoreMinimal.h"
#include "UObject/ObjectMacros.h"
#include "Materials/MaterialParameters.h"
#if WITH_EDITOR
#include "Materials/MaterialExpressionExternalCodeBase.h"
#endif // WITH_EDITOR
#include "MaterialExpressionVertexColor.generated.h"

#define UE_API MATERIALBUILD_API

#if WITH_EDITOR
struct FPropertyChangedEvent;

UCLASS(collapsecategories, hidecategories=Object, MinimalAPI, Partial, ScriptPackage=Engine)
class UMaterialExpressionVertexColor : public UMaterialExpressionExternalCodeBase
{
	GENERATED_UCLASS_BODY()

	UPROPERTY(EditAnywhere, Category = Customization, meta=(EditorOnlyLocalization))
	FParameterChannelNames ChannelNames;

	//~ Begin UObject Interface
	virtual void PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent) override;
	UE_API void ApplyChannelNames();
	//~ End UObject Interface

	//~ Begin UMaterialExpression Interface
	virtual void GetCaption(TArray<FString>& OutCaptions) const override;
	virtual FText GetKeywords() const override { return FText::FromString(TEXT("vertex color")); }
	//~ End UMaterialExpression Interface
};
#endif // WITH_EDITOR

#undef UE_API
