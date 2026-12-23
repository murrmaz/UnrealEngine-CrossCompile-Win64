// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreMinimal.h"
#include "UObject/ObjectMacros.h"
#if WITH_EDITOR
#include "Materials/MaterialExpression.h"
#endif // WITH_EDITOR
#include "MaterialExpressionSobol.generated.h"

#if WITH_EDITOR
UCLASS(MinimalAPI, Partial, ScriptPackage=Engine)
class UMaterialExpressionSobol : public UMaterialExpression
{
	GENERATED_BODY()

public:

	/** 2D integer cell in 256x256 grid.
	  * Uses cell (0,0) if not connected */
	UPROPERTY()
	FExpressionInput Cell;

	UPROPERTY(meta = (
		RequiredInput = "false", 
		Tooltip="Sobol point number. Use Const Index if not connected."))
	FExpressionInput Index;

	UPROPERTY(meta = (
		RequiredInput = "false",
		Tooltip="2D Seed for sequence randomization (0,0)-(1,1). Use Const Seed if not connected."))
	FExpressionInput Seed;

	UPROPERTY(EditAnywhere, Category = MaterialExpressionSobol, meta = (
		OverridingInputProperty = "Index", 
		Tooltip="Sobol point number. Only used if Index is not connected."))
	uint32 ConstIndex = 0;
	
	UPROPERTY(EditAnywhere, Category = MaterialExpressionSobol, meta = (
		OverridingInputProperty = "Seed",
		Tooltip="2D Seed for sequence randomization. Only used if Seed is not connected."))
	FVector2D ConstSeed = FVector2D(0.f, 0.f);

	//~ Begin UMaterialExpression Interface
	virtual void Build(FMaterialEmitter& Emitter) override;
	virtual void GetCaption(TArray<FString>& OutCaptions) const override;
	//~ End UMaterialExpression Interface
};
#endif // WITH_EDITOR



